/* The kernel random number generator (random.h): the construction of Linux 6.x drivers/char/random.c, written from
 * its description (no Linux code), with NexusOS entropy sources.
 *
 * Input pool: a BLAKE2s-256 hash state. mix_pool_bytes() feeds it; credit_init_bits() counts credited entropy up to
 * 256 bits. extract_entropy(): seed = BLAKE2s(pool); the pool is re-keyed with HASHPRF(seed, RDSEED || 0) and the output
 * is HASHPRF(seed, RDSEED || n), n = 1, 2... (forward secrecy: the old pool state cannot be recovered).
 * CRNG: a base key (reseeded from the pool when 128/256 bits are credited and then every 60 s, sooner while the uptime
 * is short) and per-CPU keys refreshed from it by fast key erasure: a ChaCha20 block is generated, its first 32 bytes
 * replace the key, the rest is output. Bulk output continues that ChaCha20 stream (counter blocks). get_random_u32/
 * u64 serve from per-CPU 96-byte batches tied to the base generation.
 *
 * Sources: interrupt timing (per-CPU fast pool, SipHash permutation, mixed every 1024 interrupts or 1 s, credit
 * count/64 bits, at least 1); a CPU-jitter source like jitterentropy (execution-time variation of a memory walk,
 * stuck/repetition/proportion health tests, 1 bit per 3 non-stuck samples with a 25 % margin; run at boot when the
 * CRNG is not ready and by waiters); RDSEED/RDRAND (64 bytes at boot credited only with random.trust_cpu, plus every
 * extraction); the boot-loader seed (random.trust_bootloader); virtio-rng (1000/1024 quality, as Linux); the seed
 * file /var/lib/nexus/random-seed (credit rules at random_seed_load).
 *
 * Locking: pool.lock and base_crng.lock are interrupts-off spinlocks (order base_crng -> pool, never the reverse);
 * per-CPU state is used with interrupts off. Wake-ups of readiness waiters: task_wake_channel and, with the big lock
 * held, event_source_changed (poll/epoll on /dev/random). */
#include "native.h"
#include "random.h"
#include "wgcrypto.h"
#include "ext4.h"
#include "boot_info.h"
#include "power.h"
#include "uaccess.h"
#include "nobkl.h"   /* lock3b */
#include "../../kernel/irqflags.h"
#include "../../kernel/pci.h"
#include "../../kernel/string.h"
#include "../../kernel/vga.h"

#define POOL_BITS 256U
#define POOL_READY_BITS 256U
#define POOL_EARLY_BITS 128U
#define RESEED_START_NS 1000000000ULL
#define RESEED_INTERVAL_NS 60000000000ULL
#define MAX_RW_COUNT 0x7FFFF000ULL
#define CAP_SYS_ADMIN 21
enum { CRNG_EMPTY, CRNG_EARLY, CRNG_READY };
enum { SRC_CPU, SRC_BOOT, SRC_JITTER, SRC_IRQ, SRC_HW, SRC_SEED, SRC_USER, SOURCES };
static const char* const source_names[SOURCES] = {"cpu", "bootloader", "jitter", "irq", "virtio-rng", "seed-file", "ioctl"};

/* BLAKE2s-256 initial state (unkeyed), as Linux's static input_pool initializer. */
static struct { struct blake2s_state hash; volatile int lock; unsigned init_bits; } pool = {
    .hash = {.h = {0x6A09E667U ^ 0x01010020U, 0xBB67AE85U, 0x3C6EF372U, 0xA54FF53AU, 0x510E527FU, 0x9B05688CU, 0x1F83D9ABU, 0x5BE0CD19U}, .out_length = 32}};
static struct { uint8_t key[32]; uint64_t birth, generation; volatile int lock; } base_crng = {.generation = 1};   /* per-CPU generation 0 = never keyed */
static volatile int crng_init;
static struct { uint8_t key[32]; uint64_t generation; } crngs[MAX_CPUS];
struct batch { uint8_t data[96]; uint64_t generation; unsigned position; };
static struct batch batches64[MAX_CPUS], batches32[MAX_CPUS];
static struct { uint64_t s[4], last_ns; unsigned count; } fast_pools[MAX_CPUS];
static bool trust_cpu = true, trust_bootloader = true, jitter_enabled = true, irq_credit = true, seed_credit = true;
static bool cpu_rdrand, cpu_rdseed;
static uint8_t ready_channel;                 /* readiness waiters; the poll/epoll source of /dev/random */
static volatile bool ready_event_pending;
static uint64_t credited[SOURCES], ready_ns;
static int ready_source = -1;

static inline uint64_t rdtsc(void) { uint32_t lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
static bool clock_ready;   /* native_clock_ns works only after time_init (random_init sets this) */
static uint64_t now_ns(void) { return clock_ready ? native_clock_ns() : 0; }
static uint64_t lock(volatile int* l) { uint64_t f = irq_save(); spin_acquire(l); return f; }
static void unlock(volatile int* l, uint64_t f) { spin_release(l); irq_restore(f); }
static void print_number(uint64_t value) { char text[24]; number64(value, text); vga_print(text); }

/* ---- architectural random sources ---- */
static bool arch_seed(uint64_t* value) {
    if (!cpu_rdseed) return false;
    for (unsigned i = 0; i < 10; i++) { uint8_t ok; __asm__ volatile("rdseed %0; setc %1" : "=r"(*value), "=qm"(ok) :: "cc"); if (ok) return true; __asm__ volatile("pause"); }
    return false;
}
static bool arch_random(uint64_t* value) {
    if (!cpu_rdrand) return false;
    for (unsigned i = 0; i < 10; i++) { uint8_t ok; __asm__ volatile("rdrand %0; setc %1" : "=r"(*value), "=qm"(ok) :: "cc"); if (ok) return true; }
    return false;
}

/* ---- input pool ---- */
static void mix_pool_bytes(const void* data, unsigned length) {
    uint64_t f = lock(&pool.lock); blake2s_update(&pool.hash, data, length); unlock(&pool.lock, f);
}
/* seed = HASH(pool); pool = keyed(HASHPRF(seed, RDSEED || 0)); out = HASHPRF(seed, RDSEED || n) for n = 1.. */
static void extract_entropy(void* out, unsigned length) {
    uint8_t seed[32], next_key[32];
    struct { uint64_t rdseed[4]; uint64_t counter; } block;
    for (unsigned i = 0; i < 4; i++) if (!arch_seed(&block.rdseed[i]) && !arch_random(&block.rdseed[i])) block.rdseed[i] = rdtsc();
    uint64_t f = lock(&pool.lock);
    blake2s_final(&pool.hash, seed);
    block.counter = 0;
    blake2s(next_key, 32, seed, 32, &block, sizeof(block));
    blake2s_init(&pool.hash, 32, next_key, 32);
    unlock(&pool.lock, f);
    wg_memzero(next_key, sizeof(next_key));
    for (uint8_t* p = out; length;) {
        unsigned part = length < 32 ? length : 32;
        block.counter++; blake2s(p, part, seed, 32, &block, sizeof(block));
        p += part; length -= part;
    }
    wg_memzero(seed, sizeof(seed)); wg_memzero(&block, sizeof(block));
}

/* ---- CRNG ---- */
static void fast_key_erasure(uint8_t key[32], uint32_t state[16], uint8_t* random_data, unsigned length) {
    uint8_t first[64];
    state[0] = 0x61707865U; state[1] = 0x3320646EU; state[2] = 0x79622D32U; state[3] = 0x6B206574U;
    memcpy(&state[4], key, 32); state[12] = state[13] = state[14] = state[15] = 0;
    chacha20_block(state, first);
    memcpy(key, first, 32); if (length) memcpy(random_data, first + 32, length);
    wg_memzero(first, sizeof(first));
}
static void hw_harvest(bool credit);
static void announce_ready(void);
/* New base key from the pool; make_ready: this reseed is the one that initializes the CRNG. */
static void crng_reseed(bool make_ready) {
    uint8_t key[32];
    hw_harvest(false);                                   /* fresh virtio-rng bytes into the pool (no credit: no recursion) */
    extract_entropy(key, sizeof(key));
    uint64_t f = lock(&base_crng.lock);
    memcpy(base_crng.key, key, sizeof(key));
    uint64_t next = base_crng.generation + 1; if (!next) next = 1;
    __atomic_store_n(&base_crng.generation, next, __ATOMIC_RELEASE);
    base_crng.birth = now_ns();
    bool newly = make_ready && crng_init != CRNG_READY;
    if (make_ready) __atomic_store_n(&crng_init, CRNG_READY, __ATOMIC_RELEASE);
    unlock(&base_crng.lock, f);
    wg_memzero(key, sizeof(key));
    if (newly) announce_ready();
}
static bool crng_has_old_seed(void) {
    if (!clock_ready) return false;
    uint64_t now = native_clock_ns(), interval = RESEED_INTERVAL_NS;
    if (now < 2 * RESEED_INTERVAL_NS) interval = now / 2 > RESEED_START_NS ? now / 2 : RESEED_START_NS;
    return now - base_crng.birth > interval;
}
bool random_ready(void) { return __atomic_load_n(&crng_init, __ATOMIC_ACQUIRE) == CRNG_READY; }
static void credit_init_bits(unsigned bits, int source) {
    if (!bits) return;
    if (bits > POOL_BITS) bits = POOL_BITS;
    uint64_t f = lock(&pool.lock);
    unsigned before = pool.init_bits, after = before + bits > POOL_BITS ? POOL_BITS : before + bits;
    pool.init_bits = after; credited[source] += bits;
    unlock(&pool.lock, f);
    if (before < POOL_READY_BITS && after >= POOL_READY_BITS) {
        if (ready_source < 0) ready_source = source;
        crng_reseed(true);
    } else if (before < POOL_EARLY_BITS && after >= POOL_EARLY_BITS) {
        f = lock(&base_crng.lock);
        if (crng_init == CRNG_EMPTY) { extract_entropy(base_crng.key, sizeof(base_crng.key)); crng_init = CRNG_EARLY; }
        unlock(&base_crng.lock, f);
    }
}
static void crng_make_state(uint32_t state[16], uint8_t* random_data, unsigned length) {
    if (!random_ready()) {
        uint64_t f = lock(&base_crng.lock);
        bool ready = crng_init == CRNG_READY;
        if (!ready) {
            if (crng_init == CRNG_EMPTY) extract_entropy(base_crng.key, sizeof(base_crng.key));
            fast_key_erasure(base_crng.key, state, random_data, length);
        }
        unlock(&base_crng.lock, f);
        if (!ready) return;
    }
    if (crng_has_old_seed()) crng_reseed(false);
    uint64_t f = irq_save();
    unsigned cpu = cpu_self()->index;
    if (crngs[cpu].generation != __atomic_load_n(&base_crng.generation, __ATOMIC_ACQUIRE)) {
        spin_acquire(&base_crng.lock);
        fast_key_erasure(base_crng.key, state, crngs[cpu].key, sizeof(crngs[cpu].key));
        crngs[cpu].generation = base_crng.generation;
        spin_release(&base_crng.lock);
    }
    fast_key_erasure(crngs[cpu].key, state, random_data, length);
    irq_restore(f);
}
void get_random_bytes(void* out, uint64_t length) {
    uint32_t state[16]; uint8_t tmp[64], *p = out;
    if (!length) return;
    unsigned first = length < 32 ? (unsigned)length : 32;
    crng_make_state(state, p, first); p += first; length -= first;
    while (length) {
        if (length < 64) { chacha20_block(state, tmp); memcpy(p, tmp, length); wg_memzero(tmp, sizeof(tmp)); break; }
        chacha20_block(state, p);
        if (!state[12]) state[13]++;
        p += 64; length -= 64;
    }
    wg_memzero(state, sizeof(state));
}
static uint64_t batched(struct batch* batches, unsigned size) {
    uint64_t value = 0;
    if (!random_ready()) { get_random_bytes(&value, size); return value; }   /* no batch carries pre-init output */
    uint64_t f = irq_save();
    struct batch* b = &batches[cpu_self()->index];
    uint64_t generation = __atomic_load_n(&base_crng.generation, __ATOMIC_ACQUIRE);
    if (b->position >= sizeof(b->data) / size || b->generation != generation) {
        get_random_bytes(b->data, sizeof(b->data)); b->position = 0; b->generation = generation;
    }
    memcpy(&value, b->data + b->position * size, size); memset(b->data + b->position * size, 0, size); b->position++;
    irq_restore(f);
    return value;
}
uint64_t get_random_u64(void) { return batched(batches64, 8); }
uint32_t get_random_u32(void) { return (uint32_t)batched(batches32, 4); }
uint32_t get_random_u32_below(uint32_t ceiling) {
    uint32_t value = get_random_u32();
    if (!ceiling) return value;
    uint64_t product = (uint64_t)ceiling * value;
    if ((uint32_t)product < ceiling) {
        uint32_t bound = (uint32_t)-ceiling % ceiling;
        while ((uint32_t)product < bound) product = (uint64_t)ceiling * get_random_u32();
    }
    return (uint32_t)(product >> 32);
}

/* ---- readiness ---- */
static void ready_event_flush(void) {
    if (ready_event_pending && kernel_lock_held()) { ready_event_pending = false; event_source_changed(&ready_channel, 1); }
}
static void announce_ready(void) {
    ready_ns = now_ns();
    task_wake_channel(&ready_channel);
    ready_event_pending = true; ready_event_flush();
    vga_print("[64] RANDOM crng init done source="); vga_print(ready_source >= 0 ? source_names[ready_source] : "reseed");
    vga_print(" uptime_ms="); print_number(ready_ns / 1000000ULL); vga_print("\n");
}

/* ---- interrupt timing: per-CPU fast pool (SipHash permutation) ---- */
static inline uint64_t rol64(uint64_t x, unsigned n) { return (x << n) | (x >> (64 - n)); }
#define SIPROUND(a, b, c, d) do { a += b; b = rol64(b, 13); b ^= a; a = rol64(a, 32); c += d; d = rol64(d, 16); d ^= c; \
                                  a += d; d = rol64(d, 21); d ^= a; c += b; b = rol64(b, 17); b ^= c; c = rol64(c, 32); } while (0)
static void fast_mix(uint64_t s[4], uint64_t v1, uint64_t v2) {
    s[3] ^= v1; SIPROUND(s[0], s[1], s[2], s[3]); s[0] ^= v1;
    s[3] ^= v2; SIPROUND(s[0], s[1], s[2], s[3]); s[0] ^= v2;
}
void random_irq(unsigned vector, uint64_t ip) {
    uint64_t f = irq_save();
    unsigned cpu = cpu_self()->index;
    fast_mix(fast_pools[cpu].s, rdtsc(), ip ^ ((uint64_t)vector << 40 | vector));
    unsigned count = ++fast_pools[cpu].count;
    uint64_t now = now_ns();
    if (count < 1024 && now - fast_pools[cpu].last_ns < 1000000000ULL) { irq_restore(f); return; }
    uint64_t copy[4]; memcpy(copy, fast_pools[cpu].s, sizeof(copy));
    fast_pools[cpu].count = 0; fast_pools[cpu].last_ns = now;
    irq_restore(f);
    mix_pool_bytes(copy, sizeof(copy)); wg_memzero(copy, sizeof(copy));
    if (irq_credit) { unsigned bits = count / 64; credit_init_bits(bits < 1 ? 1 : bits, SRC_IRQ); }
    ready_event_flush();
}

/* ---- CPU jitter (jitterentropy-style) ----
 * A sample is the TSC time of a fixed memory walk over 2 KiB; the variation comes from caches, TLB, pipeline and
 * (virtualised) host scheduling. Health tests as jitterentropy: a sample is "stuck" when its delta or the first or
 * second difference of deltas is zero (not counted); 30*3 stuck samples in a row (repetition count) or one delta
 * value filling 480 of a 512-sample window (adaptive proportion) disable crediting for this boot. A start-up test of
 * 1024 samples refuses timers that are coarse (90 % of deltas multiples of 100), stuck (90 %) or non-monotonic. */
#define JITTER_OSR 3U
#define JITTER_MEMORY 2048U
static volatile uint8_t jitter_memory[JITTER_MEMORY];
static struct { bool tested, healthy; unsigned position, rct, apt_n, apt_count; uint64_t delta, delta2, apt_base; } jit;
static uint64_t jitter_measure(void) {
    uint64_t start = rdtsc(); unsigned at = jit.position;
    for (unsigned i = 0; i < 128; i++) { at = (at + 709) & (JITTER_MEMORY - 1); jitter_memory[at] = (uint8_t)(jitter_memory[at] + 1 + (uint8_t)(start >> (i & 15))); }
    jit.position = at;
    return rdtsc() - start;
}
static int jitter_health(uint64_t delta) {   /* 1 counted, 0 stuck, -1 failed */
    uint64_t delta2 = delta - jit.delta, delta3 = delta2 - jit.delta2;
    jit.delta = delta; jit.delta2 = delta2;
    bool stuck = !delta || !delta2 || !delta3;
    if (stuck) { if (++jit.rct >= 30 * JITTER_OSR) return -1; } else jit.rct = 0;
    if (!jit.apt_n) { jit.apt_base = delta; jit.apt_count = 1; }
    else if (delta == jit.apt_base && ++jit.apt_count >= 480) return -1;
    if (++jit.apt_n >= 512) jit.apt_n = 0;
    return stuck ? 0 : 1;
}
static bool jitter_usable(void) {
    if (!jitter_enabled) return false;
    if (jit.tested) return jit.healthy;
    jit.tested = true;
    unsigned stuck = 0, coarse = 0, backwards = 0; uint64_t last = rdtsc();
    for (unsigned i = 0; i < 1024; i++) {
        uint64_t delta = jitter_measure(), now = rdtsc();
        if (now < last) backwards++;
        last = now;
        if (jitter_health(delta) == 0) stuck++;
        if (delta % 100 == 0) coarse++;
    }
    jit.rct = 0; jit.apt_n = 0;
    jit.healthy = stuck < 922 && coarse < 922 && backwards < 3;
    if (!jit.healthy) { vga_print("[64] RANDOM jitter source unusable (stuck="); print_number(stuck); vga_print(" coarse="); print_number(coarse); vga_print(")\n"); }
    return jit.healthy;
}
/* Collect for `bits` credited bits; waiter = in a task (stop on a signal). Returns the bits credited. */
static unsigned jitter_collect(unsigned bits, bool waiter) {
    if (!jitter_usable()) return 0;
    struct blake2s_state h; blake2s_init(&h, 32, NULL, 0);
    unsigned need = (bits + bits / 4) * JITTER_OSR, good = 0, budget = need * 16;
    bool failed = false;
    for (unsigned n = 0; n < budget && good < need; n++) {
        uint64_t sample[2]; sample[0] = jitter_measure(); sample[1] = rdtsc();
        int health = jitter_health(sample[0]);
        blake2s_update(&h, sample, sizeof(sample));
        if (health < 0) { failed = true; break; }
        good += (unsigned)health;
        if (waiter && (n & 1023) == 1023 && (signals_interrupt_pending() || task_exiting())) break;
    }
    uint8_t digest[32]; blake2s_final(&h, digest); mix_pool_bytes(digest, sizeof(digest)); wg_memzero(digest, sizeof(digest));
    if (failed) { jit.healthy = false; vga_print("[64] RANDOM jitter health test failed: no further jitter credit\n"); return 0; }
    unsigned gained = good >= need ? bits : good * 4 / (5 * JITTER_OSR);
    credit_init_bits(gained, SRC_JITTER);
    return gained;
}

/* ---- virtio-rng (virtio 1.x modern PCI, polled: INTx off, no used-ring interrupts) ---- */
struct vdesc { uint64_t address; uint32_t length; uint16_t flags, next; };
static struct {
    bool ready, posted; pci_device_t* pci; volatile uint8_t* common; uint64_t notify_base; uint32_t multiplier;
    uint16_t size, last_used, avail_index; volatile struct vdesc* descs; volatile uint16_t* avail; volatile uint8_t* used;
    volatile uint16_t* notify; uint8_t* buffer; volatile int lock; uint64_t bytes;
} vrng;
static inline void vbarrier(void) { __asm__ volatile("mfence" ::: "memory"); }
static uint64_t vbar(pci_device_t* d, unsigned bar) {
    if (bar > 5) return 0;
    uint32_t low = pci_read32(d->bus, d->device, d->function, (uint8_t)(0x10 + bar * 4));
    if (low & 1) return 0;
    uint64_t address = low & ~0xFULL;
    if (((low >> 1) & 3) == 2 && bar < 5) address |= (uint64_t)pci_read32(d->bus, d->device, d->function, (uint8_t)(0x14 + bar * 4)) << 32;
    return address;
}
static void vrng_post(void) {   /* vrng.lock held: one device-writable 64-byte buffer */
    vrng.descs[0].address = virt_to_phys(vrng.buffer); vrng.descs[0].length = 64; vrng.descs[0].flags = 2; vrng.descs[0].next = 0;
    vrng.avail[2 + vrng.avail_index % vrng.size] = 0; vbarrier();
    vrng.avail[1] = ++vrng.avail_index; vbarrier();
    *vrng.notify = 0; vrng.posted = true;
}
static bool vrng_setup(void) {   /* (re)negotiate on the memory allocated at probe */
    volatile uint8_t* c = vrng.common;
    c[0x14] = 0; for (unsigned i = 0; i < 1000000 && c[0x14]; i++) __asm__ volatile("pause");
    c[0x14] = 1; c[0x14] = 3;
    *(volatile uint32_t*)(c + 0x00) = 1; uint32_t high = *(volatile uint32_t*)(c + 0x04);
    if (!(high & 1)) return false;                                   /* VIRTIO_F_VERSION_1 */
    *(volatile uint32_t*)(c + 0x08) = 0; *(volatile uint32_t*)(c + 0x0C) = 0;
    *(volatile uint32_t*)(c + 0x08) = 1; *(volatile uint32_t*)(c + 0x0C) = 1;
    c[0x14] = 1 | 2 | 8;
    if (!(c[0x14] & 8)) { c[0x14] = 128; return false; }
    *(volatile uint16_t*)(c + 0x10) = 0xFFFF;                        /* no configuration-change vector */
    *(volatile uint16_t*)(c + 0x16) = 0;
    uint16_t size = *(volatile uint16_t*)(c + 0x18);
    if (!size) return false;
    if (size > 64) size = 64;
    if (size & (size - 1)) { uint16_t p = 1; while ((uint16_t)(p << 1) <= size) p <<= 1; size = p; }
    *(volatile uint16_t*)(c + 0x18) = size; vrng.size = size;
    memset((void*)vrng.descs, 0, 4096); memset((void*)vrng.avail, 0, 4096); memset((void*)vrng.used, 0, 4096);
    vrng.avail[0] = 1; vrng.avail_index = 0; vrng.last_used = 0; vrng.posted = false;   /* VIRTQ_AVAIL_F_NO_INTERRUPT */
    *(volatile uint16_t*)(c + 0x1A) = 0xFFFF;
    uint64_t d = virt_to_phys((void*)vrng.descs), a = virt_to_phys((void*)vrng.avail), u = virt_to_phys((void*)vrng.used);
    *(volatile uint32_t*)(c + 0x20) = (uint32_t)d; *(volatile uint32_t*)(c + 0x24) = (uint32_t)(d >> 32);
    *(volatile uint32_t*)(c + 0x28) = (uint32_t)a; *(volatile uint32_t*)(c + 0x2C) = (uint32_t)(a >> 32);
    *(volatile uint32_t*)(c + 0x30) = (uint32_t)u; *(volatile uint32_t*)(c + 0x34) = (uint32_t)(u >> 32);
    vrng.notify = (volatile uint16_t*)(vrng.notify_base + (uint64_t)*(volatile uint16_t*)(c + 0x1E) * vrng.multiplier);
    *(volatile uint16_t*)(c + 0x1C) = 1;
    if (*(volatile uint16_t*)(c + 0x1C) != 1) return false;
    c[0x14] = 1 | 2 | 8 | 4;
    return true;
}
static void vrng_probe(void) {
    pci_device_t* d = pci_find_device(0x1AF4, 0x1044); if (!d) d = pci_find_device(0x1AF4, 0x1005);
    if (!d || !(pci_read16(d->bus, d->device, d->function, PCI_STATUS) & 0x10)) return;
    uint64_t common = 0, notify = 0; uint32_t multiplier = 0;
    uint8_t cap = pci_read8(d->bus, d->device, d->function, 0x34) & 0xFC;
    for (unsigned guard = 0; cap && guard < 48; guard++, cap = pci_read8(d->bus, d->device, d->function, (uint8_t)(cap + 1)) & 0xFC) {
        if (pci_read8(d->bus, d->device, d->function, cap) != 0x09) continue;
        uint8_t type = pci_read8(d->bus, d->device, d->function, (uint8_t)(cap + 3)), bar = pci_read8(d->bus, d->device, d->function, (uint8_t)(cap + 4));
        uint32_t offset = pci_read32(d->bus, d->device, d->function, (uint8_t)(cap + 8)), length = pci_read32(d->bus, d->device, d->function, (uint8_t)(cap + 12));
        uint64_t base = vbar(d, bar); if (!base || !length) continue;
        if (type == 1 && !common) common = (uint64_t)(uintptr_t)mmio_map(base + offset, length, MMIO_UNCACHED);
        if (type == 2 && !notify) { notify = (uint64_t)(uintptr_t)mmio_map(base + offset, length, MMIO_UNCACHED); multiplier = pci_read32(d->bus, d->device, d->function, (uint8_t)(cap + 16)); }
    }
    if (!common || !notify) { vga_print("[64] RANDOM virtio-rng without modern capabilities: not used\n"); return; }
    uint16_t command = pci_read16(d->bus, d->device, d->function, PCI_COMMAND);
    pci_write32(d->bus, d->device, d->function, PCI_COMMAND, (command | 6U | 0x400U) & 0xFFFFU);   /* memory, bus master, INTx off */
    uint64_t descs = arena_alloc(4096), avail = arena_alloc(4096), used = arena_alloc(4096), buffer = arena_alloc(4096);
    if (!descs || !avail || !used || !buffer) {
        if (descs) arena_free(descs, 4096); if (avail) arena_free(avail, 4096); if (used) arena_free(used, 4096); if (buffer) arena_free(buffer, 4096);
        return;
    }
    vrng.pci = d; vrng.common = (volatile uint8_t*)common; vrng.notify_base = notify; vrng.multiplier = multiplier;
    vrng.descs = (void*)descs; vrng.avail = (void*)avail; vrng.used = (void*)used; vrng.buffer = (uint8_t*)buffer;
    if (!vrng_setup()) { vga_print("[64] RANDOM virtio-rng negotiation failed\n"); vrng.common[0x14] = 128; return; }
    vrng.ready = true;
    uint64_t f = lock(&vrng.lock); vrng_post(); unlock(&vrng.lock, f);
}
/* Take a completed buffer (if any) and post the next one; credit: count it as entropy (1000/1024 per bit). */
static void hw_harvest(bool credit) {
    if (!vrng.ready) return;
    uint8_t data[64]; uint32_t length = 0;
    uint64_t f = lock(&vrng.lock);
    vbarrier();
    if (vrng.posted && *(volatile uint16_t*)(vrng.used + 2) != vrng.last_used) {
        length = *(volatile uint32_t*)(vrng.used + 4 + 8 * (vrng.last_used % vrng.size) + 4);
        vrng.last_used++;
        if (length > 64) length = 64;
        memcpy(data, vrng.buffer, length); memset(vrng.buffer, 0, 64);
        vrng.bytes += length; vrng.posted = false;
        vrng_post();
    }
    unlock(&vrng.lock, f);
    if (!length) return;
    mix_pool_bytes(data, length); wg_memzero(data, sizeof(data));
    if (credit) credit_init_bits(length * 8 * 1000 / 1024, SRC_HW);
}
static void hw_wait_fill(uint64_t timeout_ns) {   /* boot: wait for the first buffer */
    for (uint64_t end = native_clock_ns() + timeout_ns; vrng.ready && vrng.posted && native_clock_ns() < end;) {
        vbarrier(); if (*(volatile uint16_t*)(vrng.used + 2) != vrng.last_used) break;
        __asm__ volatile("pause");
    }
    hw_harvest(true);
}

/* ---- boot ---- */
static bool option_off(const char* key) {
    char value[16]; if (!boot_value(key, value, sizeof(value))) return false;
    return !strcmp(value, "off") || !strcmp(value, "0") || !strcmp(value, "n") || !strcmp(value, "no") || !strcmp(value, "false");
}
static bool selftest(void);
void random_init_early(void) {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0)); cpu_rdrand = (c >> 30) & 1;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
    if (a >= 7) { __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0)); cpu_rdseed = (b >> 18) & 1; }
    trust_cpu = !option_off("random.trust_cpu"); trust_bootloader = !option_off("random.trust_bootloader");
    jitter_enabled = !option_off("random.jitter"); irq_credit = !option_off("random.irq_credit"); seed_credit = !option_off("random.seed_credit");
    uint64_t entropy[8]; unsigned arch_bits = 0;
    for (unsigned i = 0; i < 8; i++) {
        if (arch_seed(&entropy[i]) || arch_random(&entropy[i])) arch_bits += 64; else entropy[i] = rdtsc();
    }
    mix_pool_bytes(entropy, sizeof(entropy)); wg_memzero(entropy, sizeof(entropy));
    mix_pool_bytes(&boot_info, sizeof(boot_info));   /* command line, memory map, firmware tables: not secret, but unique */
    uint64_t now = rdtsc(); mix_pool_bytes(&now, sizeof(now));
    bool kat = selftest();
    vga_print("[64] RANDOM cpu rdrand="); vga_print(cpu_rdrand ? "yes" : "no"); vga_print(" rdseed="); vga_print(cpu_rdseed ? "yes" : "no");
    vga_print(" trust_cpu="); vga_print(trust_cpu ? "on" : "off"); vga_print(kat ? " selftest=pass\n" : " selftest=FAIL\n");
    if (!kat) panic("random: BLAKE2s/ChaCha20/CRNG known-answer self-test failed");
    if (trust_cpu) credit_init_bits(arch_bits, SRC_CPU);
}
void random_add_bootloader(const void* data, unsigned length, uint32_t sources) {
    if (!data || !length) return;
    mix_pool_bytes(data, length);
    /* credit only what the loader really had (boot_info rng_seed_flags): the firmware RNG with trust_bootloader; a seed
     * from RDSEED/RDRAND alone is the CPU's RNG, so random.trust_cpu=off must hold for it too; TSC jitter is no credit */
    bool firmware = sources & NEXUS_KASLR_EFI_RNG, cpu = sources & (NEXUS_KASLR_RDSEED | NEXUS_KASLR_RDRAND);
    if (trust_bootloader && !(sources & NEXUS_KASLR_WEAK) && (firmware || (cpu && trust_cpu))) credit_init_bits(length * 8, SRC_BOOT);
}
void random_add_device(const void* data, unsigned length) { if (data && length) mix_pool_bytes(data, length); }
void random_init(void) {
    clock_ready = true; base_crng.birth = native_clock_ns();
    uint64_t now[2] = {native_realtime_ns(), rdtsc()}; mix_pool_bytes(now, sizeof(now));
    if (random_ready()) { crng_reseed(false); return; }
    uint64_t start = native_clock_ns();
    unsigned gained = 0;
    for (unsigned round = 0; round < 4 && !random_ready(); round++) gained += jitter_collect(POOL_READY_BITS, false);
    vga_print("[64] RANDOM jitter bits="); print_number(gained); vga_print(" ms="); print_number((native_clock_ns() - start) / 1000000ULL);
    vga_print(random_ready() ? " crng=ready\n" : " crng=not-ready\n");
}
static void random_resume_hook(void) {}
static bool random_resumed(void) {   /* S3 / hibernation image: a restored CRNG state must not repeat its output */
    uint64_t now[3] = {native_realtime_ns(), rdtsc(), 0}; arch_random(&now[2]); mix_pool_bytes(now, sizeof(now));
    if (vrng.ready) { uint64_t f = lock(&vrng.lock); bool ok = vrng_setup(); if (ok) vrng_post(); else vrng.ready = false; unlock(&vrng.lock, f); }
    if (random_ready()) crng_reseed(false);
    return true;
}
void random_late_init(void) {
    vrng_probe();
    if (vrng.ready) {
        hw_wait_fill(200000000ULL);
        vga_print("[64] RANDOM virtio-rng bytes="); print_number(vrng.bytes); vga_print(random_ready() ? " crng=ready\n" : " crng=not-ready\n");
    }
    pm_register_hooks("random", random_resume_hook, random_resumed);
}

/* ---- waiting for the CRNG (getrandom, /dev/random): what Linux wait_for_random_bytes does ---- */
static int wait_for_random_bytes(void) {
    while (!random_ready()) {
        if (task_exiting() || signals_interrupt_pending()) return -4;
        hw_harvest(true);
        if (random_ready()) break;
        if (jitter_collect(64, true)) continue;
        int r = task_wait_until(&ready_channel, native_clock_ns() + 250000000ULL);
        if (r == -4) return -4;
    }
    return 0;
}

/* ---- user copies ---- */
/* Random bytes into validated user memory (Linux get_random_bytes_user): the ChaCha key words of the state are
 * overwritten first, so the state cannot be recovered even if the copy sleeps; short count on a fault. */
static int64_t user_bytes_mode(uint64_t address, uint64_t length, bool unlocked);
static int64_t user_bytes(uint64_t address, uint64_t length) { return user_bytes_mode(address, length, false); }
/* unlocked (lock3b, nobkl.c getrandom without the big lock): no accessible() pre-check - a fault in copy_to_user is resolved
 * by trap64's unlocked fault path or under the big lock (a bad page ends the copy short, -14 when nothing was copied) */
static int64_t user_bytes_mode(uint64_t address, uint64_t length, bool unlocked) {
    uint32_t state[16]; uint8_t block[256]; uint64_t done = 0; unsigned pages = 0;
    if (!length) return 0;
    if (length > MAX_RW_COUNT) length = MAX_RW_COUNT;
    crng_make_state(state, (uint8_t*)&state[4], 32);
    if (length <= 32) {   /* the key words themselves (Linux), as far as the memory is writable */
        const uint8_t* source = (const uint8_t*)&state[4];
        while (done < length) {
            uint64_t at = address + done, part = 4096 - (at & 4095);
            if (part > length - done) part = length - done;
            if (at < address || !(unlocked ? user_range(at, part) : accessible(at, part, true))) break;
            uint64_t left = copy_to_user((void*)at, source + done, part);
            done += part - left; if (left) break;
        }
        wg_memzero(state, sizeof(state));
        return done ? (int64_t)done : -14;
    }
    while (done < length) {
        uint64_t at = address + done, part = 4096 - (at & 4095);
        if (part > length - done) part = length - done;
        if (at < address || !(unlocked ? user_range(at, part) : accessible(at, part, true))) break;
        bool fault = false;
        for (uint64_t off = 0; off < part;) {
            unsigned n = part - off < sizeof(block) ? (unsigned)(part - off) : (unsigned)sizeof(block);
            for (unsigned b = 0; b < n; b += 64) { chacha20_block(state, block + b); if (!state[12]) state[13]++; }
            uint64_t left = copy_to_user((void*)(at + off), block, n);
            off += n - left; if (left) { fault = true; part = off; break; }
        }
        done += part;
        if (fault) break;
        if (!(++pages & 15) && done < length && !unlocked && (signals_interrupt_pending() || task_exiting())) break;   /* Linux: per page (unlocked: <= 64 KiB) */
    }
    wg_memzero(block, sizeof(block)); wg_memzero(state, sizeof(state));
    return done ? (int64_t)done : -14;
}
/* User bytes into the pool, no credit (writes to /dev/random, RNDADDENTROPY): bytes taken, or -14 when none. */
static int64_t write_pool_user(uint64_t address, uint64_t length, bool* complete) {
    uint8_t chunk[256]; uint64_t done = 0;
    if (length > MAX_RW_COUNT) length = MAX_RW_COUNT;
    while (done < length) {
        uint64_t at = address + done, part = length - done < sizeof(chunk) ? length - done : sizeof(chunk);
        if (at < address || !accessible(at, part, false)) break;
        uint64_t left = copy_from_user(chunk, (const void*)at, part);
        if (left == part) break;
        mix_pool_bytes(chunk, (unsigned)(part - left)); done += part - left;
        if (left) break;
        if (!(done & 0xFFFF) && done < length && (signals_interrupt_pending() || task_exiting())) break;
    }
    wg_memzero(chunk, sizeof(chunk));
    if (complete) *complete = done == length;
    return done || !length ? (int64_t)done : -14;
}
int64_t random_getrandom(uint64_t address, uint64_t length, uint64_t flags) {
    enum { GRND_NONBLOCK = 1, GRND_RANDOM = 2, GRND_INSECURE = 4 };
    uint32_t f = (uint32_t)flags;   /* unsigned int */
    if (f & ~(uint32_t)(GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE)) return -22;
    if ((f & (GRND_INSECURE | GRND_RANDOM)) == (GRND_INSECURE | GRND_RANDOM)) return -22;
    if (!random_ready() && !(f & GRND_INSECURE)) {
        if (f & GRND_NONBLOCK) return -11;
        int error = wait_for_random_bytes(); if (error) return error;
    }
    if (length > MAX_RW_COUNT) length = MAX_RW_COUNT;
    if (length && (address + length < address || !user_range(address, length))) return -14;
    return user_bytes(address, length);
}
/* lock3b: getrandom(2) without the big lock (nobkl.c) once the CRNG is ready (or GRND_INSECURE): the CRNG has its own locks.
 * Waiting for it, and requests above 64 KiB (user_bytes checks for signals there, which needs the lock), take the locked path. */
int64_t random_getrandom_unlocked(uint64_t address, uint64_t length, uint64_t flags) {
    uint32_t f = (uint32_t)flags;
    if ((f & ~7U) || (f & 6U) == 6U || length > 65536) return NOBKL_SLOW;   /* errors and big requests: random_getrandom decides */
    if (!random_ready() && !(f & 4U)) return NOBKL_SLOW;
    if (length && (address + length < address || !user_range(address, length))) return -14;
    return user_bytes_mode(address, length, true);
}
int64_t random_read_user(uint64_t address, uint64_t length, bool random_device, bool nonblock) {
    if (!random_ready()) {
        if (random_device) {
            if (nonblock) return -11;
            int error = wait_for_random_bytes(); if (error) return error;
        } else jitter_collect(POOL_READY_BITS, true);   /* /dev/urandom: try to initialize, never wait (Linux) */
    }
    return user_bytes(address, length);
}
int64_t random_write_user(uint64_t address, uint64_t length) { return write_pool_user(address, length, NULL); }
uint32_t random_poll(void) { return (random_ready() ? 0x041U : 0U) | 0x104U; }   /* POLLIN|POLLRDNORM once ready; POLLOUT|POLLWRNORM */
void* random_event_source(void) { return &ready_channel; }
int random_ioctl(uint64_t command, uint64_t argument) {
    bool admin = credentials_capable(credentials_current(), NULL, CAP_SYS_ADMIN);
    switch ((uint32_t)command) {
    case 0x80045200: {   /* RNDGETENTCNT */
        if (!accessible(argument, 4, true)) return -14;
        return uput32(argument, pool.init_bits);
    }
    case 0x40045201: {   /* RNDADDTOENTCNT */
        if (!admin) return -1;
        if (!accessible(argument, 4, false)) return -14;
        int32_t count = (int32_t)uget32(argument);
        if (count < 0) return -22;
        credit_init_bits((unsigned)count, SRC_USER); ready_event_flush(); return 0;
    }
    case 0x40085203: {   /* RNDADDENTROPY: struct rand_pool_info { int entropy_count, buf_size; __u32 buf[]; } */
        if (!admin) return -1;
        if (!accessible(argument, 8, false)) return -14;
        int32_t count = (int32_t)uget32(argument), size = (int32_t)uget32(argument + 4);
        if (count < 0) return -22;
        if (size < 0) return -14;
        bool complete = false; int64_t taken = write_pool_user(argument + 8, (uint64_t)size, &complete);
        if (taken < 0) return (int)taken;
        if (!complete) return -14;   /* crediting needs all of it in the pool */
        credit_init_bits((unsigned)count, SRC_USER); ready_event_flush(); return 0;
    }
    case 0x5204: case 0x5206:   /* RNDZAPENTCNT, RNDCLEARPOOL: privileged no-ops (the pool is never cleared) */
        return admin ? 0 : -1;
    case 0x5207:   /* RNDRESEEDCRNG */
        if (!admin) return -1;
        if (!random_ready()) return -61;   /* ENODATA */
        crng_reseed(false); return 0;
    default: return -22;
    }
}

/* ---- /proc/sys/kernel/random ---- */
static uint8_t boot_id[16]; static volatile int boot_id_lock; static bool boot_id_set;
static unsigned format_uuid(char* out, const uint8_t u[16]) {
    unsigned n = 0;
    for (unsigned i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[n++] = '-';
        out[n++] = "0123456789abcdef"[u[i] >> 4]; out[n++] = "0123456789abcdef"[u[i] & 15];
    }
    out[n++] = '\n'; out[n] = 0; return n;
}
static void make_uuid(uint8_t u[16]) { get_random_bytes(u, 16); u[6] = (uint8_t)((u[6] & 0x0F) | 0x40); u[8] = (uint8_t)((u[8] & 0x3F) | 0x80); }
int random_sysctl_text(const char* name, char* out, unsigned capacity) {
    if (capacity < 40) return -22;
    char number[24]; uint64_t value;
    if (!strcmp(name, "boot_id") || !strcmp(name, "uuid")) {
        uint8_t u[16];
        if (name[0] == 'b') {
            uint64_t f = lock(&boot_id_lock);
            if (!boot_id_set) { make_uuid(boot_id); boot_id_set = true; }
            memcpy(u, boot_id, 16); unlock(&boot_id_lock, f);
        } else make_uuid(u);
        return (int)format_uuid(out, u);
    }
    if (!strcmp(name, "entropy_avail")) value = __atomic_load_n(&pool.init_bits, __ATOMIC_RELAXED);
    else if (!strcmp(name, "poolsize") || !strcmp(name, "write_wakeup_threshold")) value = POOL_BITS;
    else if (!strcmp(name, "urandom_min_reseed_secs")) value = RESEED_INTERVAL_NS / 1000000000ULL;
    else return -2;
    number64(value, number); unsigned n = strlen(number); memcpy(out, number, n); out[n++] = '\n'; out[n] = 0;
    return (int)n;
}
uint32_t random_sysctl_mode(const char* name) {
    return !strcmp(name, "urandom_min_reseed_secs") || !strcmp(name, "write_wakeup_threshold") ? 0100644 : 0100444;
}
/* Linux proc_do_rointvec: root may write the two tunables, the value is accepted and ignored. */
int64_t random_sysctl_write(const char* name, uint64_t address, uint64_t count) {
    (void)address;
    return random_sysctl_mode(name) == 0100644 ? (int64_t)count : -13;
}

/* ---- the persistent seed file ----
 * /var/lib/nexus/random-seed: "NXSEED01", flags (bit 0: creditable), payload size, 512 bytes. The kernel loads it after
 * the root mount and writes a fresh one at once (refresh) and at every orderly shutdown (disk_shutdown), like
 * systemd-random-seed. Credit rules: the creditable flag is written only when the CRNG was ready, it is cleared on
 * disk (and the disk flushed) BEFORE the old seed is credited, so a crash or a copied disk never credits the same
 * seed twice; random.seed_credit=0 never credits; a read-only root never credits (the flag cannot be cleared); an
 * ext4 seed is credited only when it is a regular file owned by root and not accessible to group/others (it is
 * created root:root 0600). On a FAT32 root /var/lib/nexus is root-private by kernel policy (kernel.c root_private_path:
 * no access without CAP_DAC_OVERRIDE/READ_SEARCH), the equivalent of 0700. A new seed file is created only where that
 * state directory exists (an installed system; test and application disks stay unmodified). "a copied disk": a cloned image still carries the refreshed, creditable seed (as systemd's). */
#define SEED_PATH "/var/lib/nexus/random-seed"
#define SEED_PAYLOAD 512U
struct seed_file { char magic[8]; uint32_t flags, size; uint8_t payload[SEED_PAYLOAD]; };
static bool seed_established;
/* A fresh seed with the flag clear, flushed; then the flag (only when `creditable`), flushed: a torn write never leaves
 * a creditable flag over bytes that were already credited. */
static int seed_put(fat32_file_t* file, bool creditable) {   /* 0 or -5 */
    static struct seed_file s;
    memcpy(s.magic, "NXSEED01", 8); s.flags = 0; s.size = SEED_PAYLOAD;
    get_random_bytes(s.payload, SEED_PAYLOAD);
    if (disk_posix() && !file->mount) {   /* root:root 0600 (it may be credited at the next boot) */
        struct ext4_attr a = {.valid = EXT4_ATTR_MODE | EXT4_ATTR_UID | EXT4_ATTR_GID, .mode = 0600};
        if ((file->mode & 07777) != 0600 || file->uid || file->gid) ext4_setattr(file, &a);
    }
    int written = fat32_write_file(file, 0, sizeof(s), &s);
    wg_memzero(&s, sizeof(s));
    if (written != (int)sizeof(s) || disk_sync()) return -5;
    if (creditable) {
        uint32_t flags = 1;
        if (fat32_write_file(file, 8, 4, &flags) != 4 || disk_sync()) return -5;
    }
    return 0;
}
/* The system's state directory: made by the installer (sysinstall.py) and by Aurora's root phase; a disk without it (test
 * and application disks) is never written to. */
static bool seed_dir(void) { fat32_file_t dir; return fat32_lookup("/var/lib/nexus", &dir) && dir.is_dir; }
void random_seed_load(void) {
    fat32_file_t file; bool readonly = disk_is_readonly();
    if (!fat32_lookup(SEED_PATH, &file)) {
        if (readonly || !seed_dir()) return;
        if (fat32_create_path(SEED_PATH, false, &file)) { vga_print("[64] RANDOM seed file cannot be created\n"); return; }
        seed_established = seed_put(&file, random_ready()) == 0;
        vga_print(seed_established ? "[64] RANDOM seed file created\n" : "[64] RANDOM seed file write failed\n");
        return;
    }
    if (file.is_dir) return;
    static struct seed_file s; memset(&s, 0, sizeof(s));
    int got = fat32_read_file(&file, 0, sizeof(s), &s);
    if (got <= 0) { vga_print("[64] RANDOM seed file unreadable\n"); return; }
    bool valid = got == (int)sizeof(s) && !memcmp(s.magic, "NXSEED01", 8) && s.size == SEED_PAYLOAD;
    const char* why = "credited";
    bool credit = valid && (s.flags & 1);
    if (!credit) why = valid ? "not creditable" : "invalid format";
    else if (!seed_credit) { credit = false; why = "random.seed_credit=0"; }
    else if (readonly) { credit = false; why = "read-only root"; }
    else if (disk_posix() && (file.uid != 0 || (file.mode & 077) || (file.mode & 0170000) != 0100000)) { credit = false; why = "not root-owned 0600"; }
    if (credit) { uint32_t none = 0; if (fat32_write_file(&file, 8, 4, &none) != 4 || disk_sync()) { credit = false; why = "flag not clearable"; } }
    if (valid) mix_pool_bytes(s.payload, SEED_PAYLOAD); else mix_pool_bytes(&s, (unsigned)got);
    wg_memzero(&s, sizeof(s));
    if (credit) credit_init_bits(SEED_PAYLOAD * 8, SRC_SEED);
    vga_print("[64] RANDOM seed file loaded: "); vga_print(why); vga_print(random_ready() ? " crng=ready\n" : " crng=not-ready\n");
    if (readonly) return;
    seed_established = seed_put(&file, random_ready()) == 0;   /* refresh: never reuse the loaded seed */
    vga_print(seed_established ? "[64] RANDOM seed file refreshed creditable=" : "[64] RANDOM seed refresh failed creditable=");
    vga_print(random_ready() ? "1\n" : "0\n");
}
void random_seed_save(void) {
    if (disk_is_readonly()) return;
    fat32_file_t file;
    if (!seed_established) {   /* the state directory appeared during this boot (Aurora's root phase): start the seed now */
        if (fat32_lookup(SEED_PATH, &file) || !seed_dir() || fat32_create_path(SEED_PATH, false, &file)) return;
        seed_established = true;
    } else if (!fat32_lookup(SEED_PATH, &file) || file.is_dir) return;
    bool ok = seed_put(&file, random_ready()) == 0;
    vga_print(ok ? "[64] RANDOM seed file saved creditable=" : "[64] RANDOM seed file save failed creditable="); vga_print(random_ready() ? "1\n" : "0\n");
}

/* ---- known-answer self-test (boot): BLAKE2s (RFC 7693), ChaCha20 (RFC 8439 2.3.2), and the CRNG construction itself
 * against a host model (extract with a fixed RDSEED block, re-keyed pool, fast key erasure, one more block). ---- */
static bool selftest(void) {
    static const uint8_t abc[32] = {0x50, 0x8C, 0x5E, 0x8C, 0x32, 0x7C, 0x14, 0xE2, 0xE1, 0xA7, 0x2B, 0xA3, 0x4E, 0xEB, 0x45, 0x2F,
                                    0x37, 0x45, 0x8B, 0x20, 0x9E, 0xD6, 0x3A, 0x29, 0x4D, 0x99, 0x9B, 0x4C, 0x86, 0x67, 0x59, 0x82};
    static const uint8_t chacha_head[16] = {0x10, 0xF1, 0xE7, 0xE4, 0xD1, 0x3B, 0x59, 0x15, 0x50, 0x0F, 0xDD, 0x1F, 0xA3, 0x20, 0x71, 0xC4};
    static const uint8_t construction[32] = {0x75, 0xE1, 0x29, 0x6C, 0x76, 0x63, 0x9F, 0x65, 0xBD, 0x49, 0x27, 0x28, 0xED, 0x64, 0xEE, 0x9D,
                                             0xF8, 0x81, 0xA0, 0xB3, 0xE4, 0x61, 0xF4, 0x44, 0x56, 0xBE, 0x92, 0x2B, 0xC7, 0x7B, 0x99, 0xDD};
    uint8_t out[32], block64[64]; bool ok = true;
    blake2s(out, 32, NULL, 0, "abc", 3); ok &= !memcmp(out, abc, 32);
    uint32_t state[16] = {0x61707865U, 0x3320646EU, 0x79622D32U, 0x6B206574U, 0x03020100U, 0x07060504U, 0x0B0A0908U, 0x0F0E0D0CU,
                          0x13121110U, 0x17161514U, 0x1B1A1918U, 0x1F1E1D1CU, 1, 0x09000000U, 0x4A000000U, 0};
    chacha20_block(state, block64); ok &= !memcmp(block64, chacha_head, 16) && state[12] == 2;
    /* construction */
    struct blake2s_state h; blake2s_init(&h, 32, NULL, 0); blake2s_update(&h, "NexusOS CRNG construction self-test", 35);
    uint8_t seed[32], next_key[32], stream[32], key2[32], data[32], more[64], pool2[32];
    blake2s_final(&h, seed);
    struct { uint64_t rdseed[4]; uint64_t counter; } blk = {{1, 2, 3, 4}, 0};
    blake2s(next_key, 32, seed, 32, &blk, sizeof(blk));
    blk.counter = 1; blake2s(stream, 32, seed, 32, &blk, sizeof(blk));
    memcpy(key2, stream, 32); fast_key_erasure(key2, state, data, 32); chacha20_block(state, more);
    blake2s_init(&h, 32, next_key, 32); blake2s_update(&h, "second", 6); blake2s_final(&h, pool2);
    blake2s_init(&h, 32, NULL, 0);
    blake2s_update(&h, next_key, 32); blake2s_update(&h, stream, 32); blake2s_update(&h, key2, 32); blake2s_update(&h, data, 32);
    blake2s_update(&h, more, 64); blake2s_update(&h, pool2, 32); blake2s_final(&h, out);
    ok &= !memcmp(out, construction, 32);
    wg_memzero(state, sizeof(state));
    return ok;
}
