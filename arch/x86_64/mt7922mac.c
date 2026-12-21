/* MT7922 PCIe TXWI/TXP and RXD. All bus fields are little endian on x86-64. */
#include "mt7922mac.h"

static uint32_t u32le(const uint8_t* p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
unsigned rz_channel(unsigned f) {
    if (f >= 2412 && f <= 2472 && (f - 2407) % 5 == 0) return (f - 2407) / 5;
    if (f >= 5180 && f <= 5240 && f % 20 == 0) return (f - 5000) / 5;
    return 0;
}
static unsigned header_size(const uint8_t* frame, unsigned n) {
    if (n < 24 || n > RZ_MPDU || (frame[0] & 3)) return 0;
    unsigned type = (frame[0] >> 2) & 3;
    if (type != 0 && type != 2) return 0;
    unsigned h = 24;
    if (type == 2) {
        if ((frame[1] & 3) == 3) h += 6;
        if (frame[0] & 0x80) h += 2 + ((frame[1] & 0x80) ? 4 : 0);
    }
    return h <= n ? h : 0;
}

int rz_rx_decode(const uint8_t* data, unsigned length, struct rz_mpdu* out) {
    if (!data || !out || length < 24) return -22;
    uint32_t first = u32le(data), flags = u32le(data + 4), meta = u32le(data + 8);
    unsigned n = first & 0xffff;
    if ((first >> 27) != 2 || n < 24 || n > length) return -22;
    /* No header translation, hardware decryption, aggregates or damaged frames. */
    /* CM/CLM indicate a key or cipher mismatch. The hardware can report a
     * cipher in this case even though the protected MPDU is untouched.
     * Preserve the IV and MIC for the software CCMP verifier. */
    bool cipher = (flags & 0x001f0000U) != 0;
    if (cipher && !(flags & 0x01800000U)) return -74;
    if ((flags & 0x1e000000U) || (meta & 0x03802000U) || (data[16] & 3)) return -74;
    unsigned channel = data[13], freq = channel <= 13 ? 2407 + 5 * channel : 5000 + 5 * channel;
    if (!channel || rz_channel(freq) != channel) return -22;
    unsigned pos = 24;
    if (flags & (1U << 14)) pos += 16; /* group 4 */
    if (flags & (1U << 11)) pos += 16; /* group 1 */
    if (flags & (1U << 12)) pos += 8;  /* group 2 */
    int signal = -128;
    if (flags & (1U << 13)) {
        if (pos + 8 > n) return -22;
        for (unsigned i = 0; i < 2; i++) {
            unsigned rcpi = data[pos + 4 + i];
            int dbm = (int)(rcpi / 2) - 110;
            if (rcpi && rcpi <= 220 && dbm > signal) signal = dbm;
        }
        pos += 8;
        if (flags & (1U << 15)) pos += 72;
    } else if (flags & (1U << 15)) return -22;
    pos += ((meta >> 14) & 3) * 2;
    if (pos >= n || !header_size(data + pos, n - pos)) return -22;
    if (cipher && (!(data[pos+1]&0x40) || n-pos < header_size(data+pos,n-pos)+16)) return -74;
    *out = (struct rz_mpdu){data + pos, n - pos, freq, signal};
    return 0;
}

/* The NIC can complete descriptor fetch before it releases the referenced payload.
 * Reuse requires both a TX status report and a token-free event, in either order. */
int rz_tx_prepare(struct rz_tx_pool* pool, struct rz_tx_buffer* buffers, uint64_t dma,
                  unsigned wcid, unsigned omac, const uint8_t* frame, unsigned n, uint64_t cookie) {
    if (!pool || !buffers || !frame || !dma || (dma & 3) || dma > 0x100000000ULL - RZ_TX_DEPTH * sizeof(*buffers)
        || wcid > 1023 || omac > 63) return -22;
    unsigned h = header_size(frame, n);
    if (!h) return -22;
    unsigned index = 0;
    while (index < RZ_TX_DEPTH && pool->slots[index].active) index++;
    if (index == RZ_TX_DEPTH) return -11;
    unsigned serial = ++pool->sequence;
    unsigned pid = 32 + index + (serial % 3) * RZ_TX_DEPTH;
    unsigned token = (serial % 128) * RZ_TX_DEPTH + index;
    pool->slots[index] = (struct rz_tx_slot){cookie, pid, wcid, token, true, false, false};
    struct rz_tx_buffer* b = &buffers[index];
    unsigned type = (frame[0] >> 2) & 3, subtype = frame[0] >> 4;
    unsigned group = frame[4] & 1;
    unsigned tid = type == 2 && (subtype & 8) ? frame[(frame[1] & 3) == 3 ? 30 : 24] & 7 : 0;
    unsigned sequence = ((unsigned)frame[23] << 4) | (frame[22] >> 4);
    for (unsigned i = 0; i < n; i++) b->frame[i] = frame[i];
    uint32_t* w = b->txwi;
    for (unsigned i = 0; i < 16; i++) w[i] = 0;
    w[0] = (n + 32) | (type == 0 ? 16U << 25 : 0);
    w[1] = 0x80020000U | (omac << 24) | (tid << 20) | ((h / 2) << 11) | wcid;
    w[2] = (type << 4) | subtype | (group << 10);
    w[3] = 0x90000000U | (sequence << 16) | (15 << 11) | group;
    w[5] = (1 << 10) | pid;
    w[7] = (type << 20) | (subtype << 16);
    w[8] = 0x8000 | token;
    w[10] = (uint32_t)(dma + index * sizeof(*b) + sizeof(b->txwi));
    w[11] = 0x8000 | n;
    return (int)index;
}

int rz_tx_report(struct rz_tx_pool* pool, const uint8_t* txs, unsigned n, struct rz_result* result) {
    if (!pool || !txs || !result || n < 32) return -22;
    unsigned pid = txs[15], wcid = (u32le(txs + 8) >> 16) & 1023;
    struct rz_tx_slot* s = &pool->slots[pid % RZ_TX_DEPTH];
    if (!s->active || s->reported || s->pid != pid || s->wcid != wcid) return -2;
    *result = (struct rz_result){s->cookie, !(u32le(txs) & 0x70000)};
    s->reported = true;
    if (s->released) s->active = false;
    return 0;
}
int rz_tx_release(struct rz_tx_pool* pool, unsigned token) {
    if (!pool) return -22;
    struct rz_tx_slot* s = &pool->slots[token % RZ_TX_DEPTH];
    if (!s->active || s->released || s->token != token) return -2;
    s->released = true;
    if (s->reported) s->active = false;
    return 0;
}

/* Band 0 data queues. Configure only with a stopped engine. The caller owns
 * bus mastering and must quiesce it before detaching these rings. */
enum { RZ_TX0 = 0xd4300, RZ_RX2 = 0xd4520 };
#define RZ_DONE (1U << 31)
#define RZ_LAST (1U << 30)
static uint32_t dma_addr(struct rz_link* q, void* p) {
    return (uint32_t)(q->dma + ((uintptr_t)p - (uintptr_t)q->memory));
}
static void put(struct rz_link* q, unsigned reg, uint32_t value) {
    q->io.write(q->io.opaque, reg, value);
}
int rz_link_init(struct rz_link* q, struct rz_data_memory* m, uint64_t base, const struct rz_mmio* io) {
    if (!q || !m || !base || (base & 4095) || base > 0x100000000ULL - sizeof(*m) ||
        !io || !io->write || !io->read) return -22;
    if ((io->read(io->opaque, 0xd4208) & 15) || io->read(io->opaque, RZ_TX0 + 12) ||
        io->read(io->opaque, RZ_RX2 + 12)) return -16;
    *q = (struct rz_link){.memory=m, .io=*io, .dma=base};
    for (unsigned i = 0; i < RZ_TX_DEPTH; i++) {
        m->tx[i] = (struct rz_descriptor){0, RZ_DONE, 0, 0};
        m->rx[i] = (struct rz_descriptor){dma_addr(q, m->receive[i]), RZ_RX_BYTES << 16, 0, 0};
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    put(q, RZ_TX0, dma_addr(q, m->tx));
    put(q, RZ_TX0 + 4, RZ_TX_DEPTH);
    put(q, RZ_TX0 + 8, 0);
    put(q, RZ_RX2, dma_addr(q, m->rx));
    put(q, RZ_RX2 + 4, RZ_TX_DEPTH);
    put(q, RZ_RX2 + 8, RZ_TX_DEPTH - 1);
    return 0;
}
void rz_link_detach(struct rz_link* q) {
    if (!q || !q->memory) return;
    put(q, RZ_TX0 + 4, 0); put(q, RZ_TX0, 0);
    put(q, RZ_RX2 + 4, 0); put(q, RZ_RX2, 0);
    q->memory = NULL;
}
int rz_link_send(struct rz_link* q, unsigned wcid, unsigned omac, const uint8_t* frame, unsigned n, uint64_t cookie) {
    if (!q || !q->memory) return -19;
    struct rz_data_memory* m = q->memory;
    struct rz_descriptor* d = &m->tx[q->tx_next];
    unsigned next = (q->tx_next + 1) % RZ_TX_DEPTH;
    unsigned consumer = q->io.read(q->io.opaque, RZ_TX0 + 12);
    if (consumer >= RZ_TX_DEPTH) return -19;
    if (consumer == next || !(__atomic_load_n(&d->control, __ATOMIC_ACQUIRE) & RZ_DONE)) return -11;
    int id = rz_tx_prepare(&q->pool, m->buffers, dma_addr(q,m->buffers), wcid, omac, frame, n, cookie);
    if (id < 0) return id;
    if (q->legacy_2g) {
        /* Probe requests use the discovery rate even during background scans.
         * Other frames use the lowest mandatory rate advertised by the AP. */
        unsigned rate = frame[0] == 0x40 ? 0 : q->basic_rate;
        m->buffers[id].txwi[2] |= (1U << 31) | (1U << 13);
        m->buffers[id].txwi[6] = (rate << 16) | (1U << 2);
    }
    d->address = dma_addr(q, m->buffers[id].txwi);
    d->second = d->info = 0;
    __atomic_store_n(&d->control, (64U << 16) | RZ_LAST, __ATOMIC_RELEASE);
    q->tx_next = next;
    put(q, RZ_TX0 + 8, next);
    return id;
}
/* Validate the complete notification before returning a single TX buffer.
 * A TX-free pair header names a station and is not part of the MSDU count. */
int rz_link_event(struct rz_link* q, const uint8_t* data, unsigned bytes) {
    if (!q || !data || bytes < 8) return -22;
    unsigned kind = u32le(data) >> 27;
    unsigned n = u32le(data) & 0xffff;
    if (n > bytes || n < 8) return -74;
    if (kind == 6) {
        unsigned count = (u32le(data) >> 16) & 1023, end = 8;
        if (count > RZ_TX_DEPTH) return -74;
        for (unsigned i = 0; i < count; end += 4) {
            if (n - end < 4) return -74;
            if (!(u32le(data + end) >> 31)) i++;
        }
        for (unsigned off = 8; off < end; off += 4) {
            uint32_t info = u32le(data + off);
            if (!(info >> 31)) rz_tx_release(&q->pool, info >> 16);
        }
        return 0;
    }
    if (kind != 0 || n < 40 || (n - 8) % 32) return -74;
    for (unsigned off = 8; off < n; off += 32) {
        struct rz_result result;
        if ((u32le(data + off) & 0x01000000U) ||
            rz_tx_report(&q->pool, data + off, 32, &result)) continue;
        if (result.cookie && q->completion) q->completion(q->completion_context, &result);
    }
    return 0;
}
int rz_link_receive(struct rz_link* q, void* context, void (*deliver)(void*, const struct rz_mpdu*)) {
    if (!q || !q->memory || !deliver) return -22;
    unsigned slot = q->rx_next;
    struct rz_descriptor* d = &q->memory->rx[slot];
    uint32_t state = __atomic_load_n(&d->control, __ATOMIC_ACQUIRE);
    if (!(state & RZ_DONE)) return -11;
    unsigned bytes = (state >> 16) & 0x3fff;
    int result = -74;
    if ((state & RZ_LAST) && bytes >= 8 && bytes <= RZ_RX_BYTES) {
        const uint8_t* data = (const uint8_t*)q->memory->receive[slot];
        unsigned kind = u32le(data) >> 27;
        if (kind == 0 || kind == 6) result = rz_link_event(q, data, bytes);
        else {
            struct rz_mpdu mpdu;
            result = rz_rx_decode(data, bytes, &mpdu);
            if (!result) deliver(context, &mpdu);
        }
    }
    d->info = d->second = 0;
    __atomic_store_n(&d->control, RZ_RX_BYTES << 16, __ATOMIC_RELEASE);
    q->rx_next = (slot + 1) % RZ_TX_DEPTH;
    put(q, RZ_RX2 + 8, slot);
    return result;
}
