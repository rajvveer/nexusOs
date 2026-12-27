/* The kernel random number generator (random.c): Linux 6.x drivers/char/random.c semantics.
 *
 * An input pool (a BLAKE2s hash, 256-bit capacity) collects entropy: interrupt timing, a CPU-jitter source, RDSEED/
 * RDRAND, a boot-loader seed, virtio-rng and the persistent seed file. Once 256 bits were credited the ChaCha20 CRNG
 * is "ready"; it reseeds from the pool every 60 s (sooner early in boot), per-CPU keys use fast key erasure, and
 * get_random_u32/u64 come from per-CPU batches. Nothing here blocks except the user-space paths that must wait for
 * the CRNG (getrandom without GRND_INSECURE/GRND_NONBLOCK, /dev/random reads).
 *
 * Boot options (Linux names where Linux has them): random.trust_cpu=on|off (credit RDSEED/RDRAND at boot; default on),
 * random.trust_bootloader=on|off (credit the boot-loader seed; default on), random.jitter=off (no CPU-jitter credit),
 * random.irq_credit=off (interrupt timing mixed but not credited), random.seed_credit=0 (never credit the seed file). */
#ifndef NEXUS_RANDOM_H
#define NEXUS_RANDOM_H
#include "../../kernel/types.h"

void random_init_early(void);     /* kernel64_main after platform_init: CPU RNG, boot information, command line */
void random_init(void);           /* after time_init: jitter entropy until the CRNG is ready */
void random_late_init(void);      /* after the PCI scan: virtio-rng, suspend/resume hooks */
void random_seed_load(void);      /* after the root mount: /var/lib/nexus/random-seed (credit rules: random.c) */
void random_seed_save(void);      /* disk_shutdown: a fresh seed for the next boot */
void random_irq(unsigned vector, uint64_t ip);   /* trap64, device interrupts (interrupts off, big lock held) */
void random_add_bootloader(const void* data, unsigned length, uint32_t sources);   /* boot loader seed + its NEXUS_KASLR_*
                                 * source flags (credit: EFI RNG per trust_bootloader, CPU RNG also per trust_cpu, TSC none) */
void random_add_device(const void* data, unsigned length);       /* device identity (MACs, serials): mixed, no credit */

void get_random_bytes(void* out, uint64_t length);   /* never blocks; before the CRNG is ready: Linux semantics */
uint32_t get_random_u32(void);
uint64_t get_random_u64(void);
uint32_t get_random_u32_below(uint32_t ceiling);    /* uniform in [0, ceiling) (Lemire), ceiling 0: any value */
bool random_ready(void);

/* User-space ABI */
int64_t random_getrandom(uint64_t address, uint64_t length, uint64_t flags);   /* getrandom(2) */
int64_t random_read_user(uint64_t address, uint64_t length, bool random_device, bool nonblock);   /* /dev/random, /dev/urandom */
int64_t random_write_user(uint64_t address, uint64_t length);                  /* writes mix (no credit) */
int random_ioctl(uint64_t command, uint64_t argument);                         /* RNDGETENTCNT ... RNDRESEEDCRNG */
uint32_t random_poll(void);                                                    /* POLLIN once ready, POLLOUT always */
void* random_event_source(void);
/* /proc/sys/kernel/random/NAME (NAME after the directory): text, mode, write */
int random_sysctl_text(const char* name, char* out, unsigned capacity);
uint32_t random_sysctl_mode(const char* name);
int64_t random_sysctl_write(const char* name, uint64_t address, uint64_t count);
#endif
