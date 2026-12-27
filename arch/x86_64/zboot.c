/* zboot.c - the BIOS half of the compressed kernel image (kernel.bin version 2, zimage.py; entry in zboot.asm).
 *
 * Runs in 32-bit protected mode without paging (flat segments from BIOS stage 2), from its copy at ZBASE:
 *  1. unpacks the flat kernel to its load address with the bounds-checked inflate.h decoder and checks its CRC-32;
 *  2. KASLR (kaslr.c): unless `nokaslr` is on the command line (built-in line, stage 2's NXCMDLINE, QEMU fw_cfg
 *     opt/nexus/cmdline), picks a random 2 MiB-aligned slide from RDSEED/RDRAND/TSC, adds it to every relocation site
 *     of the unpacked image (the header's table) and records it in the image's struct nexus_kaslr_info;
 *  3. hands the kernel its entropy and the built-in command line at NEXUS_BIOS_HANDOFF (boot_info.h);
 * and returns the kernel's start32 (0 after a message on COM1 when anything is wrong: the stub then halts).
 * Compiled for i686 (the kernel's own "unsupported CPU" check must still run on 32-bit-only CPUs). */
#include "boot_info.h"
#include "inflate.h"

#define ZBASE 0x1000000u
#define LOAD 0x100000u

/* the compiler may emit calls to these for structure copies */
void* memset(void* target, int value, unsigned count) {
    volatile uint8_t* p = target; while (count--) *p++ = (uint8_t)value; return target;
}
void* memcpy(void* target, const void* source, unsigned count) {
    volatile uint8_t* d = target; const volatile uint8_t* s = source; while (count--) *d++ = *s++; return target;
}
#include "kaslr_boot.h"

static inline void outb(uint16_t port, uint8_t value) { __asm__ volatile("outb %0,%1" :: "a"(value), "Nd"(port)); }
static inline void outw(uint16_t port, uint16_t value) { __asm__ volatile("outw %0,%1" :: "a"(value), "Nd"(port)); }
static inline uint8_t inb(uint16_t port) { uint8_t value; __asm__ volatile("inb %1,%0" : "=a"(value) : "Nd"(port)); return value; }
static void serial_init(void) {   /* COM1 115200 8N1, as entry.asm sets it up again */
    outb(0x3F9, 0); outb(0x3FB, 0x80); outb(0x3F8, 1); outb(0x3F9, 0); outb(0x3FB, 3);
}
static void serial_print(const char* text) {
    for (; *text; text++) {
        for (unsigned spins = 0; spins < 100000 && !(inb(0x3FD) & 0x20); spins++) {}
        outb(0x3F8, (uint8_t)*text);
    }
}
static void serial_number(uint32_t value) {
    char digits[12]; unsigned n = 0;
    do { digits[n++] = (char)('0' + value % 10); value /= 10; } while (value);
    char text[12]; unsigned k = 0; while (n) text[k++] = digits[--n]; text[k] = 0;
    serial_print(text);
}

/* ---- CPU features and entropy ---- */
static bool has_cpuid(void) {
    uint32_t before, after;
    __asm__ volatile("pushfl; popl %0; movl %0,%1; xorl $0x200000,%1; pushl %1; popfl; pushfl; popl %1; pushl %0; popfl"
                     : "=&r"(before), "=&r"(after));
    return ((before ^ after) & 0x200000) != 0;
}
static void cpuid(uint32_t leaf, uint32_t r[4]) {
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(0));
}
static bool cpu_tsc, cpu_rdrand, cpu_rdseed;
static void cpu_features(void) {
    if (!has_cpuid()) return;
    uint32_t r[4]; cpuid(0, r); uint32_t max = r[0];
    cpuid(1, r); cpu_tsc = (r[3] >> 4) & 1; cpu_rdrand = (r[2] >> 30) & 1;
    if (max >= 7) { cpuid(7, r); cpu_rdseed = (r[1] >> 18) & 1; }
}
static uint64_t tsc(void) {   /* 0 on CPUs without one (the kernel refuses those anyway) */
    if (!cpu_tsc) return 0;
    uint32_t low, high; __asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
    return (uint64_t)high << 32 | low;
}
static bool rdrand32(uint32_t* value) {
    for (unsigned tries = 0; tries < 10; tries++) { uint8_t ok; __asm__ volatile("rdrand %0; setc %1" : "=r"(*value), "=qm"(ok)); if (ok) return true; }
    return false;
}
static bool rdseed32(uint32_t* value) {
    for (unsigned tries = 0; tries < 100; tries++) { uint8_t ok; __asm__ volatile("rdseed %0; setc %1" : "=r"(*value), "=qm"(ok)); if (ok) return true; __asm__ volatile("pause"); }
    return false;
}
/* One 64-bit draw: hardware sources when present, always folded with TSC jitter (the PIT counter between reads). */
static uint64_t pool;
static uint64_t draw(uint32_t* sources) {
    uint32_t a = 0, b = 0;
    if (cpu_rdseed && rdseed32(&a) && rdseed32(&b)) { pool ^= (uint64_t)a << 32 | b; *sources |= NEXUS_KASLR_RDSEED; }
    if (cpu_rdrand && rdrand32(&a) && rdrand32(&b)) { pool = kaslr_mix64(pool ^ ((uint64_t)a << 32 | b)); *sources |= NEXUS_KASLR_RDRAND; }
    for (unsigned i = 0; i < 8; i++) {
        uint64_t t = tsc();
        outb(0x43, 0); uint8_t low = inb(0x40), high = inb(0x40);   /* PIT channel 0 latch: timer phase */
        pool = kaslr_mix64(pool ^ t ^ ((uint64_t)high << 8 | low) << 48);
    }
    if (cpu_tsc) *sources |= NEXUS_KASLR_TSC;
    return pool = kaslr_mix64(pool + 0x9E3779B97F4A7C15ULL);
}

/* ---- command line ---- */
static char options[3 * NEXUS_BOOT_CMDLINE_MAX];
static unsigned options_used;
static void options_add(const volatile char* text, unsigned max) {
    if (options_used && options_used + 1 < sizeof(options)) options[options_used++] = ' ';
    for (unsigned i = 0; i < max && text[i] && options_used + 1 < sizeof(options); i++)
        options[options_used++] = text[i] >= ' ' && text[i] < 127 ? text[i] : ' ';
    options[options_used] = 0;
}
static void options_fw_cfg(void) {   /* QEMU fw_cfg file opt/nexus/cmdline (tests), as boot_info.c reads it */
    outw(0x510, 0);
    if (inb(0x511) != 'Q' || inb(0x511) != 'E' || inb(0x511) != 'M' || inb(0x511) != 'U') return;
    outw(0x510, 0x19);
    uint32_t count = 0; for (unsigned i = 0; i < 4; i++) count = count << 8 | inb(0x511);
    static const char name[] = "opt/nexus/cmdline";
    uint16_t selector = 0; uint32_t size = 0;
    for (uint32_t i = 0; i < count && i < 0x1000; i++) {
        uint8_t entry[64]; bool match = !selector;
        for (unsigned j = 0; j < 64; j++) entry[j] = inb(0x511);
        for (unsigned j = 0; j < sizeof(name) && match; j++) if (entry[8 + j] != (uint8_t)name[j]) match = false;
        if (match) { size = (uint32_t)entry[0] << 24 | (uint32_t)entry[1] << 16 | (uint32_t)entry[2] << 8 | entry[3]; selector = (uint16_t)(entry[4] << 8 | entry[5]); }
    }
    if (!selector || !size) return;
    char text[NEXUS_BOOT_CMDLINE_MAX]; unsigned n = 0;
    outw(0x510, selector);
    for (uint32_t i = 0; i < size && n + 1 < sizeof(text); i++) { char c = (char)inb(0x511); if (!c) break; text[n++] = c == '\n' || c == '\r' || c == '\t' ? ' ' : c; }
    text[n] = 0; options_add(text, n);
}
static uint32_t fail(const char* why) {
    serial_print("[zboot] cannot start the kernel: "); serial_print(why); serial_print("\n");
    outb(0xF4, 0x13);   /* QEMU isa-debug-exit (tests): exit status 39; real hardware: no device there */
    return 0;
}

/* KASLR: choose the slide, apply the relocation table, record both in the image. Returns an error text or NULL. */
static const char* kaslr(const struct nexus_kernel_header* h, uint32_t* sources) {
    if (h->header_size < sizeof(*h) || !h->kaslr_offset) return NULL;   /* a kernel without KASLR support */
    if (h->kaslr_offset > h->image_size - sizeof(struct nexus_kaslr_info) || (h->kaslr_offset & 15)) return "invalid KASLR structure offset";
    struct nexus_kaslr_info* info = (struct nexus_kaslr_info*)(LOAD + h->kaslr_offset);
    if (info->magic != NEXUS_KASLR_MAGIC) return "no KASLR structure in the image";
    uint64_t slide; uint32_t flags;
    const char* value; uint64_t random = kaslr_word(options, "nokaslr", &value) ? 0 : draw(sources);
    const char* error = kaslr_choose(options, true, random, *sources, &slide, &flags);
    if (error) return error;
    if (slide) {
        if (!h->reloc_size || h->reloc_offset > h->file_size || h->reloc_size > h->file_size - h->reloc_offset ||
            h->reloc_bytes < 8 || h->reloc_bytes > 0x400000) return "missing or invalid KASLR relocation table";
        uint8_t* table = (uint8_t*)((ZBASE + h->file_size + 4095) & ~4095u);   /* scratch after this stub's copy */
        struct inflate_stream stream; uint32_t produced;
        if (inflate_raw(table, h->reloc_bytes, (const uint8_t*)ZBASE + h->reloc_offset, h->reloc_size, &stream, &produced) != INFLATE_OK ||
            produced != h->reloc_bytes || inflate_crc32(table, produced) != h->reloc_crc32) return "KASLR relocation table corrupt";
        if ((error = kaslr_relocate((uint8_t*)LOAD, h->image_size, table, produced, slide))) return error;
    }
    info->slide = slide; info->flags = flags; info->slots = KASLR_SLOTS;
    return NULL;
}

uint32_t zboot_main(const struct nexus_kernel_header* h) {
    serial_init(); cpu_features();
    uint64_t start = tsc();
    if (h->version != 2 || h->header_size < NEXUS_KERNEL_HEADER_V2_SIZE || h->method != NEXUS_ZIMAGE_DEFLATE || h->load_address != LOAD ||
        h->payload_offset < NEXUS_KERNEL_HEADER_V2_SIZE || h->payload_offset > h->file_size ||
        h->payload_size > h->file_size - h->payload_offset || !h->image_size || h->image_size < sizeof(struct nexus_kaslr_info) ||
        h->memory_end > NEXUS_KERNEL_LIMIT || h->memory_end < LOAD + (uint64_t)h->image_size ||
        h->entry32 < LOAD || h->entry32 >= LOAD + (uint64_t)h->image_size)
        return fail("invalid compressed-image header");
    struct inflate_stream stream; uint32_t produced;
    int status = inflate_raw((uint8_t*)LOAD, h->image_size, (const uint8_t*)ZBASE + h->payload_offset, h->payload_size, &stream, &produced);
    if (status != INFLATE_OK || produced != h->image_size) return fail(status == INFLATE_TRUNCATED ? "payload truncated" : "payload corrupt");
    if (inflate_crc32((const uint8_t*)LOAD, h->image_size) != h->image_crc32) return fail("unpacked image CRC-32 mismatch");
    /* the command line the kernel will see on this path: built-in, stage 2's (disk boots), QEMU fw_cfg */
    const char* builtin = h->header_size >= sizeof(*h) && h->cmdline_offset && h->file_size >= NEXUS_BOOT_CMDLINE_MAX &&
                          h->cmdline_offset <= h->file_size - NEXUS_BOOT_CMDLINE_MAX ?
                          (const char*)(ZBASE + h->cmdline_offset) : "";
    options_add(builtin, NEXUS_BOOT_CMDLINE_MAX - 1);
    const volatile char* stage2 = (const volatile char*)0x8500;
    static const char tag[] = "NXCMDLINE=";
    bool tagged = true; for (unsigned i = 0; i < sizeof(tag) - 1; i++) if (stage2[i] != tag[i]) tagged = false;
    if (tagged) options_add(stage2 + sizeof(tag) - 1, 0xF0 - (sizeof(tag) - 1));
    options_fw_cfg();
    uint32_t sources = 0;
    const char* error = kaslr(h, &sources);
    if (error) return fail(error);
    /* hand-off: entropy for the kernel CRNG (fresh draws, never the slide's) and the built-in command line */
    struct nexus_bios_handoff* handoff = (struct nexus_bios_handoff*)NEXUS_BIOS_HANDOFF;
    memset(handoff, 0, sizeof(*handoff));
    uint32_t seed_sources = 0;
    for (unsigned i = 0; i < 64; i += 8) { uint64_t r = draw(&seed_sources); memcpy(handoff->seed + i, &r, 8); }
    pool = 0;
    handoff->seed_size = 64; handoff->seed_flags = seed_sources | (seed_sources & (NEXUS_KASLR_RDSEED | NEXUS_KASLR_RDRAND) ? 0 : NEXUS_KASLR_WEAK);
    for (unsigned i = 0; i + 1 < NEXUS_BOOT_CMDLINE_MAX && builtin[i]; i++) handoff->cmdline[i] = builtin[i];
    handoff->magic = NEXUS_BIOS_HANDOFF_MAGIC;
    serial_print("[zboot] kernel unpacked: "); serial_number(h->payload_size); serial_print(" -> ");
    serial_number(h->image_size); serial_print(" bytes, CRC-32 ok");
    if (start) { serial_print(", "); serial_number((uint32_t)((tsc() - start) >> 10)); serial_print(" Kcycles"); }
    serial_print("\n");
    return (uint32_t)h->entry32;
}
