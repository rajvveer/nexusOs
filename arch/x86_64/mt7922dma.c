/* RZ616 WFDMA boot queues, polled. See docs/RZ616_PCIE.md for scope and register sources. */
#include "mt7922dma.h"

enum { OWN = 0xe0010, POWER = 0xe00f0, IRQ = 0xd4204, CONFIG = 0xd4208,
       RESET_TX = 0xd420c, DELAY = 0xd42f0, TX_PREFETCH = 0xd4600, RX_PREFETCH = 0xd4680,
       ENABLE = 5, BUSY = 10, LAST = 1U << 30 };
#define DONE (1U << 31)
static const unsigned regs[] = {0xd4400, 0xd4410, 0xd4500, 0xd4540};
_Static_assert(sizeof(struct rz_descriptor) == 16, "WFDMA descriptor size");

static uint32_t rd(struct rz_transport* q, unsigned reg) { return q->io.read(q->io.opaque, reg); }
static void wr(struct rz_transport* q, unsigned reg, uint32_t v) { q->io.write(q->io.opaque, reg, v); }
static uint64_t now(void* opaque) {
    struct rz_transport* q = opaque;
    return q->io.ms(q->io.opaque);
}
static bool expired(struct rz_transport* q, uint64_t start, unsigned timeout, unsigned spins) {
    __asm__ volatile("pause");
    return spins >= 50000000U || now(q) - start >= timeout;
}
static int poll_bits(struct rz_transport* q, unsigned reg, unsigned mask, unsigned want, unsigned timeout) {
    uint64_t start = now(q);
    for (unsigned spins = 0;; spins++) {
        uint32_t v = rd(q, reg);
        if (v == 0xffffffffU) return -19;
        if ((v & mask) == want) return 0;
        if (expired(q, start, timeout, spins)) return -110;
    }
}
static uint32_t address(struct rz_memory* m, uint64_t base, void* p) {
    return (uint32_t)(base + ((uintptr_t)p - (uintptr_t)m));
}

int rz_open(struct rz_transport* q, const struct rz_mmio* io, struct rz_memory* m, uint64_t base) {
    if (!q || !io || !io->read || !io->write || !io->ms || !m || !base ||
        (base & 4095) || base > 0x100000000ULL - sizeof(*m)) return MT7922_FW_ARGUMENT;
    *q = (struct rz_transport){.io = *io, .memory = m};
    wr(q, OWN, 2);
    int status = poll_bits(q, OWN, 4, 0, 250);
    if (status) return status;
    q->owned = true;
    uint32_t config = rd(q, CONFIG);
    /* Refuse to repoint live or stale rings owned by another driver. */
    if (config & (ENABLE | BUSY)) return MT7922_FW_BUSY;
    for (unsigned i = 0; i < 4; i++)
        if (rd(q, regs[i] + 12) != 0) return MT7922_FW_BUSY;
    wr(q, IRQ, 0);
    wr(q, DELAY, 0);
    wr(q, RESET_TX, 0xffffffffU);
    for (unsigned i = 0; i < 5; i++) wr(q, RX_PREFETCH + (i ? i + 1 : 0) * 4, (i << 22) | 4);
    for (unsigned i = 0; i < 7; i++) wr(q, TX_PREFETCH + i * 4, ((i + 5) << 22) | 4);
    wr(q, TX_PREFETCH + 64, 0x03400004);
    wr(q, TX_PREFETCH + 68, 0x03800004);
    for (unsigned i = 0; i < 4; i++) {
        for (unsigned j = 0; j < RZ_SLOTS; j++) {
            m->ring[i][j] = (struct rz_descriptor){
                address(m, base, m->payload[i][j]), i < 2 ? DONE : RZ_PACKET << 16, 0, 0};
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);
        wr(q, regs[i], address(m, base, m->ring[i]));
        wr(q, regs[i] + 4, RZ_SLOTS);
        wr(q, regs[i] + 8, i < 2 ? 0 : RZ_SLOTS - 1);
    }
    /* TX/RX completion writeback, little endian, 32-bit descriptors and MCU packet layout. */
    config = (config & ~(1U << 27)) | 0x5020b870U;
    wr(q, CONFIG, config);
    wr(q, CONFIG, config | ENABLE);
    q->running = true;
    return poll_bits(q, CONFIG, ENABLE, ENABLE, 100);
}

int rz_stop(struct rz_transport* q) {
    if (q->running) {
        uint32_t config = rd(q, CONFIG);
        if (config == 0xffffffffU) return -19;
        wr(q, CONFIG, config & ~ENABLE);
        int status = poll_bits(q, CONFIG, BUSY | ENABLE, 0, 250);
        if (status) return status;
        q->running = false;
        for (unsigned i = 0; i < 4; i++) {
            wr(q, regs[i] + 4, 0);
            wr(q, regs[i], 0);
        }
    }
    if (q->owned) {
        wr(q, OWN, 1);
        q->owned = false;
        return poll_bits(q, OWN, 4, 4, 250);
    }
    return 0;
}

static int submit(void* opaque, unsigned ring, const uint8_t* packet, unsigned size, unsigned timeout) {
    struct rz_transport* q = opaque;
    if (!q->running || q->failed || !packet || !size || size > RZ_PACKET ||
        (ring != 16 && ring != 17)) return MT7922_FW_ARGUMENT;
    unsigned i = ring - 16, slot = q->next[i];
    struct rz_descriptor* d = &q->memory->ring[i][slot];
    if (!(__atomic_load_n(&d->control, __ATOMIC_ACQUIRE) & DONE)) return MT7922_FW_BUSY;
    for (unsigned k = 0; k < size; k++) q->memory->payload[i][slot][k] = packet[k];
    __atomic_store_n(&d->control, (size << 16) | LAST, __ATOMIC_RELEASE);
    q->next[i] = (slot + 1) % RZ_SLOTS;
    wr(q, regs[i] + 8, q->next[i]);
    uint64_t start = now(q);
    for (unsigned spins = 0; !(__atomic_load_n(&d->control, __ATOMIC_ACQUIRE) & DONE); spins++) {
        if (expired(q, start, timeout, spins)) { q->failed = true; return -110; }
    }
    return 0;
}

static int receive(void* opaque, uint8_t header[36], unsigned timeout) {
    struct rz_transport* q = opaque;
    if (!q->running || q->failed || !header) return MT7922_FW_ARGUMENT;
    uint64_t start = now(q);
    for (unsigned spins = 0;; spins++) {
        for (unsigned i = 2; i < 4; i++) {
            unsigned slot = q->next[i];
            struct rz_descriptor* d = &q->memory->ring[i][slot];
            uint32_t flags = __atomic_load_n(&d->control, __ATOMIC_ACQUIRE);
            if (!(flags & DONE)) continue;
            unsigned n = (flags >> 16) & 0x3fff;
            if (!(flags & LAST) || n < 36 || n > RZ_PACKET) {
                q->failed = true;
                return MT7922_FW_RESPONSE;
            }
            for (unsigned k = 0; k < 36; k++) header[k] = q->memory->payload[i][slot][k];
            d->info = 0;
            __atomic_store_n(&d->control, RZ_PACKET << 16, __ATOMIC_RELEASE);
            q->next[i] = (slot + 1) % RZ_SLOTS;
            wr(q, regs[i] + 8, slot);
            return (int)n;
        }
        if (expired(q, start, timeout, spins)) { q->failed = true; return -110; }
    }
}
static int wait_state(void* opaque, enum mt7922_wifi_state state, unsigned timeout) {
    struct rz_transport* q = opaque;
    if (!q->running || q->failed) return MT7922_FW_ARGUMENT;
    unsigned bits = state == MT7922_POWER_ON ? 1 : 3;
    return poll_bits(q, POWER, bits, bits, timeout);
}
struct mt7922_pcie_bus rz_bus(struct rz_transport* q) {
    return (struct mt7922_pcie_bus){q, submit, receive, wait_state, now};
}
