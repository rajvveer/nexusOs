/* KASLR: the kernel image's boot-time virtual slide (wave 3, boot3).
 *
 * The kernel is linked at KERNEL_VMA + physical (linker.ld) and always loaded at physical 0x100000. The loaders
 * (zboot.c on BIOS paths, uefi/bootx64.c on UEFI) pick a random 2 MiB-aligned slide below
 * NEXUS_KASLR_RANGE - NEXUS_KERNEL_LIMIT, add it to every absolute in-image relocation of the unpacked image
 * (zimage.py's table, from the --emit-relocs link) and record it in kaslr_info below; start32 (entry.asm) then maps
 * the image at KERNEL_VMA + slide instead of KERNEL_VMA, and virt_to_phys (native.h) subtracts it. Physical addresses
 * (entry.asm PA(), boot tables, DMA) do not move. `nokaslr` keeps the linked addresses.
 *
 * kaslr_info is found by the build (zimage.py) through its magic; it must stay initialized data. */
#include "native.h"
#include "boot_info.h"
#include "../../kernel/string.h"
#include "../../kernel/vga.h"

static void say(const char* s) { vga_print(s); }

extern uint8_t __text_start[], __rodata_end[];
__attribute__((used, aligned(16))) struct nexus_kaslr_info kaslr_info = {
    .magic = NEXUS_KASLR_MAGIC, .text_start = (uint64_t)__text_start, .rodata_end = (uint64_t)__rodata_end,
};

static void say_hex(uint64_t value) {
    char text[19]; text[0] = '0'; text[1] = 'x';
    for (int i = 0; i < 16; i++) text[2 + i] = "0123456789ABCDEF"[(value >> (60 - 4 * i)) & 15];
    text[18] = 0; say(text);
}
static void say_decimal(uint64_t value) {
    char digits[21]; unsigned n = 0;
    do { digits[n++] = (char)('0' + value % 10); value /= 10; } while (value);
    char text[21]; unsigned k = 0; while (n) text[k++] = digits[--n]; text[k] = 0; say(text);
}
/* Boot log line (kernel64_main): the serial console and the kernel log (dmesg_restrict=1 by default, like the other
 * kernel addresses in it); the host symbolizer (ksymbolize.py) subtracts the slide it reports. */
void kaslr_report(void) {
    uint32_t f = kaslr_info.flags;
    say("[64] KASLR ");
    if (f & NEXUS_KASLR_DISABLED) say("off (nokaslr)");
    else if (!(f & (NEXUS_KASLR_RANDOM | NEXUS_KASLR_FORCED))) say(kaslr_info.slide ? "slide set by an unknown loader" : "off (the loader applied no slide)");
    else say(f & NEXUS_KASLR_FORCED ? "forced (kaslr.slide=)" : "on");
    say(" slide="); say_hex(kaslr_info.slide); say(" text="); say_hex((uint64_t)__text_start);
    if (f & NEXUS_KASLR_RANDOM) {
        say(" slots="); say_decimal(kaslr_info.slots); say(" by="); say(f & NEXUS_KASLR_UEFI ? "uefi" : "bios-stub"); say(" entropy=");
        bool any = false;
        static const struct { uint32_t bit; const char* name; } sources[] = {
            {NEXUS_KASLR_EFI_RNG, "efi-rng"}, {NEXUS_KASLR_RDSEED, "rdseed"}, {NEXUS_KASLR_RDRAND, "rdrand"}, {NEXUS_KASLR_TSC, "tsc"}};
        for (unsigned i = 0; i < sizeof(sources) / sizeof(sources[0]); i++)
            if (f & sources[i].bit) { if (any) say("+"); say(sources[i].name); any = true; }
        if (f & NEXUS_KASLR_WEAK) say(" (WEAK: no hardware or firmware random source, TSC jitter only)");
    }
    say("\n");
}
/* Image-relative helpers for code that maps or symbolizes the kernel image (hibernate.c, kernel.c). */
uint64_t kaslr_image_va(uint64_t physical) { return KERNEL_VMA + kaslr_info.slide + physical; }
bool kaslr_build_identity(uint8_t out[32]) {   /* zimage.py's SHA-256 of the unrelocated text + rodata, if present */
    uint8_t any = 0; for (unsigned i = 0; i < 32; i++) any |= kaslr_info.build_sha256[i];
    if (!any) return false;
    memcpy(out, kaslr_info.build_sha256, 32); return true;
}
