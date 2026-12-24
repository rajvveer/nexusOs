/* kaslr_boot.h - KASLR slide choice and relocation, shared by the two loaders (zboot.c: BIOS stub, i686;
 * uefi/bootx64.c: UEFI loader). Freestanding; the includer provides the integer types, bool and boot_info.h.
 *
 * The slide is a NEXUS_KASLR_ALIGN multiple in [0, NEXUS_KASLR_RANGE - NEXUS_KERNEL_LIMIT]: the whole image + BSS stays
 * in the first GiB above KERNEL_VMA (one page directory, entry.asm boot_kpd) and every sign-extended 32-bit address in
 * the top 2 GiB. Command line: `nokaslr` keeps the linked addresses; `kaslr.slide=N` (decimal or 0x hex bytes) forces a
 * slide (tests; the UEFI loader ignores it under Secure Boot). */
#ifndef NEXUS_KASLR_BOOT_H
#define NEXUS_KASLR_BOOT_H

#define KASLR_SLOTS ((uint32_t)((NEXUS_KASLR_RANGE - NEXUS_KERNEL_LIMIT) / NEXUS_KASLR_ALIGN) + 1)

static inline uint64_t kaslr_mix64(uint64_t x) {   /* SplitMix64 finalizer */
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL; x ^= x >> 27; x *= 0x94D049BB133111EBULL; x ^= x >> 31; return x;
}
/* `word` as a whole option ("nokaslr") or an option prefix ending in '=' ("kaslr.slide="); *value = what follows. */
static bool kaslr_word(const char* line, const char* word, const char** value) {
    for (const char* p = line; *p; p++) {
        if (p != line && p[-1] != ' ') continue;
        unsigned i = 0; while (word[i] && p[i] == word[i]) i++;
        if (word[i] || !i) continue;
        if (word[i - 1] == '=' || !p[i] || p[i] == ' ') { *value = p + i; return true; }
    }
    return false;
}
static bool kaslr_number(const char* p, uint64_t* out) {   /* decimal or 0x hex, up to the next space */
    uint64_t v = 0; unsigned digits = 0;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        for (p += 2; *p && *p != ' '; p++, digits++) {
            unsigned d = *p >= '0' && *p <= '9' ? (unsigned)(*p - '0') : (*p | 32) >= 'a' && (*p | 32) <= 'f' ? (unsigned)((*p | 32) - 'a' + 10) : 16;
            if (d > 15 || digits >= 16) return false;
            v = v << 4 | d;
        }
    } else for (; *p && *p != ' '; p++, digits++) { if (*p < '0' || *p > '9' || digits >= 18) return false; v = v * 10 + (uint64_t)(*p - '0'); }
    *out = v; return digits > 0;
}
/* The slide for this boot from the command line and a random value. Returns an error text or NULL. */
static const char* kaslr_choose(const char* options, bool allow_forced, uint64_t random, uint32_t sources, uint64_t* slide, uint32_t* flags) {
    const char* value;
    *slide = 0; *flags = 0;
    if (kaslr_word(options, "nokaslr", &value)) { *flags = NEXUS_KASLR_DISABLED; return NULL; }
    if (allow_forced && kaslr_word(options, "kaslr.slide=", &value)) {
        if (!kaslr_number(value, slide) || (*slide & (NEXUS_KASLR_ALIGN - 1)) || *slide > NEXUS_KASLR_RANGE - NEXUS_KERNEL_LIMIT)
            return "kaslr.slide= is not a 2 MiB multiple below 1016 MiB";
        *flags = NEXUS_KASLR_FORCED; return NULL;
    }
    *slide = (uint64_t)((uint32_t)(random >> 32) % KASLR_SLOTS) * NEXUS_KASLR_ALIGN;
    *flags = NEXUS_KASLR_RANDOM | sources | (sources & (NEXUS_KASLR_RDSEED | NEXUS_KASLR_RDRAND | NEXUS_KASLR_EFI_RNG) ? 0 : NEXUS_KASLR_WEAK);
    return NULL;
}
/* Next site of a ULEB128-delta list (zimage.py); false at a malformed or truncated entry. */
static bool kaslr_next(const uint8_t* table, uint32_t bytes, uint32_t* at, uint64_t* site) {
    uint64_t delta = 0;
    for (unsigned shift = 0; shift < 35; shift += 7) {
        if (*at >= bytes) return false;
        uint8_t byte = table[(*at)++]; delta |= (uint64_t)(byte & 0x7F) << shift;
        if (!(byte & 0x80)) { *site += delta; return true; }
    }
    return false;
}
/* Add `slide` to every site of the unpacked relocation table (zimage.py: u32 count64, u32 count32, then each list's
 * image offsets ascending as ULEB128 deltas) in the unpacked image. Every entry is checked before anything is written.
 * Returns an error text or NULL. */
static const char* kaslr_relocate(uint8_t* image, uint32_t image_size, const uint8_t* table, uint32_t table_bytes, uint64_t slide) {
    if (table_bytes < 8) return "KASLR relocation table size mismatch";
    uint32_t count[2]; memcpy(&count[0], table, 4); memcpy(&count[1], table + 4, 4);
    for (unsigned pass = 0; pass < 2; pass++) {
        uint32_t at = 8;
        for (unsigned kind = 0; kind < 2; kind++) {
            uint64_t site = 0; unsigned width = kind ? 4 : 8;
            for (uint32_t i = 0; i < count[kind]; i++) {
                if (!kaslr_next(table, table_bytes, &at, &site)) return "KASLR relocation table truncated or malformed";
                if (image_size < width || site > image_size - width) return "KASLR relocation outside the image";
                if (!pass) continue;
                if (!kind) { uint64_t v; memcpy(&v, image + site, 8); v += slide; memcpy(image + site, &v, 8); }
                else {
                    uint32_t v; memcpy(&v, image + site, 4); v += (uint32_t)slide; memcpy(image + site, &v, 4);
                    if (!(v & 0x80000000u)) return "KASLR slide moved a sign-extended address out of the top 2 GiB";
                }
            }
        }
        if (at != table_bytes) return "KASLR relocation table size mismatch";
    }
    return NULL;
}
#endif
