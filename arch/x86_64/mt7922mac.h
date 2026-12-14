#ifndef NEXUS_MT7922MAC_H
#define NEXUS_MT7922MAC_H
#include "../../kernel/types.h"

/* Connac2 raw 802.11 path. The Nexus softmac owns encryption, sequences and MLME. */
#define RZ_MPDU 2400
#define RZ_TX_DEPTH 32
struct rz_tx_buffer { uint32_t txwi[16]; uint8_t frame[RZ_MPDU]; };
struct rz_tx_slot {
    uint64_t cookie;
    unsigned pid, wcid, token;
    bool active, reported, released;
};
struct rz_tx_pool {
    struct rz_tx_slot slots[RZ_TX_DEPTH];
    unsigned sequence;
};
struct rz_mpdu { const uint8_t* frame; unsigned length, freq; int signal; };
struct rz_result { uint64_t cookie; bool acked; };

unsigned rz_channel(unsigned frequency);
int rz_rx_decode(const uint8_t* data, unsigned length, struct rz_mpdu* out);
int rz_tx_prepare(struct rz_tx_pool* pool, struct rz_tx_buffer* buffers, uint64_t dma,
                  unsigned wcid, unsigned omac, const uint8_t* frame, unsigned length, uint64_t cookie);
int rz_tx_report(struct rz_tx_pool* pool, const uint8_t* txs, unsigned length, struct rz_result* result);
int rz_tx_release(struct rz_tx_pool* pool, unsigned token);
#include "mt7922dma.h"
#define RZ_RX_BYTES 4096
struct rz_data_memory {
    struct rz_descriptor tx[RZ_TX_DEPTH], rx[RZ_TX_DEPTH];
    struct rz_tx_buffer buffers[RZ_TX_DEPTH];
    uint32_t receive[RZ_TX_DEPTH][RZ_RX_BYTES/4];
};
struct rz_link {
    void* completion_context;
    void (*completion)(void*, const struct rz_result*);
    struct rz_tx_pool pool;
    struct rz_mmio io;
    struct rz_data_memory* memory;
    unsigned tx_next, rx_next;
    bool legacy_2g;
    uint8_t basic_rate;
    uint64_t dma;
};
int rz_link_init(struct rz_link*, struct rz_data_memory*, uint64_t base, const struct rz_mmio*);
void rz_link_detach(struct rz_link*);
int rz_link_send(struct rz_link*, unsigned wcid, unsigned omac, const uint8_t*, unsigned, uint64_t cookie);
int rz_link_event(struct rz_link*, const uint8_t* data, unsigned bytes);
int rz_link_receive(struct rz_link*, void* context, void (*deliver)(void*, const struct rz_mpdu*));
#endif
