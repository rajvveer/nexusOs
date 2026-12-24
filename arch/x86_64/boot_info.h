/* Versioned boot hand-off shared by both boot paths.
 *
 * - BIOS: boot/boot2.asm leaves VBE data at 0x9000 and the E820 map at 0x9100; boot_info.c converts
 *   them into this structure (the only code that still reads those blocks).
 * - UEFI: uefi/bootx64.c fills it from GOP, the final UEFI memory map and the ACPI configuration
 *   table, then jumps to start64 (entry.asm) with RDI = its physical address (below 4 GiB).
 *
 * The kernel copies it (through its direct map) into `boot_info` before anything else runs; generic code
 * (screen, physical memory, ACPI) reads only that copy. All addresses are physical. */
#ifndef NEXUS_BOOT_INFO_H
#define NEXUS_BOOT_INFO_H
#include "../../kernel/types.h"

#define NEXUS_BOOT_MAGIC 0x4F464E4942584EULL     /* "NXBINFO" */
#define NEXUS_BOOT_VERSION 1
#define NEXUS_BOOT_MEMORY_MAX 64
#define NEXUS_BOOT_CMDLINE_MAX 256

enum nexus_boot_source { NEXUS_BOOT_BIOS = 1, NEXUS_BOOT_UEFI = 2 };
/* Pixel layouts. XRGB8888 = bytes B,G,R,X in memory (VBE direct colour 8:16/8:8/8:0, UEFI
 * PixelBlueGreenRedReserved8BitPerColor): the only layout the console and /dev/fb0 accept. */
enum nexus_fb_format { NEXUS_FB_NONE = 0, NEXUS_FB_XRGB8888 = 1, NEXUS_FB_XBGR8888 = 2, NEXUS_FB_OTHER = 3 };
/* flags */
#define NEXUS_BOOT_NO_TRAMPOLINE 1u   /* the AP start page 0x7000 is not free RAM: run on the BSP only */
#define NEXUS_BOOT_KERNEL_COPIED 2u   /* UEFI: kernel range was boot-services memory, copied after exit */
#define NEXUS_BOOT_SECURE_BOOT 4u     /* UEFI firmware reported SecureBoot=1 (loader read the EFI variable) */
#define NEXUS_BOOT_KERNEL_VERIFIED 8u /* the loader verified KERNEL.BIN's RSA-2048/SHA-256 signature before jumping */
#define NEXUS_BOOT_CMDLINE_POLICY 16u /* Secure Boot: unsigned options filtered by uefi/cmdline_policy.h (refused: cmdline_refused) */

struct nexus_boot_range { uint64_t base, size; };
/* Raw firmware memory map: BIOS E820 (type 1-7) or UEFI (EFI memory type, attributes' low 32 bits); adjacent
 * entries with equal type and attributes are merged; at most NEXUS_BOOT_REGIONS_MAX are kept. */
#define NEXUS_BOOT_REGIONS_MAX 160
struct nexus_boot_region { uint64_t base, size; uint32_t type, attributes; };
/* Display discovery for diagnostics (diag.c) and the console: the firmware's mode list, why the mode
 * was chosen, and the monitor's EDID (UEFI EDID Active/Discovered protocol or VBE/DDC). */
#define NEXUS_BOOT_MODES_MAX 48
enum { NEXUS_EDID_NONE = 0, NEXUS_EDID_ACTIVE = 1, NEXUS_EDID_DISCOVERED = 2, NEXUS_EDID_DDC = 3 };
enum { NEXUS_MODE_KEPT = 0, NEXUS_MODE_OPTION = 1, NEXUS_MODE_NATIVE = 2, NEXUS_MODE_DEFAULT = 3, NEXUS_MODE_FIRMWARE = 4,
       NEXUS_MODE_LARGEST = 5 };
struct nexus_boot_mode { uint16_t width, height; uint8_t format, flags; uint16_t pitch_pixels; };   /* flags 1 = chosen */
struct nexus_boot_display {
    uint32_t edid_size;                                   /* bytes kept in edid[] (0 = none) */
    uint8_t edid_source, mode_count, reason, edid_virtual;   /* NEXUS_EDID_*, modes listed, NEXUS_MODE_*, 1 = VM display */
    uint32_t native_width, native_height;                 /* EDID preferred timing (0 = unknown or a VM display) */
    uint32_t mode_total;                                  /* modes the firmware reported (may exceed the list) */
    struct nexus_boot_mode modes[NEXUS_BOOT_MODES_MAX];
    uint8_t edid[256];
};
struct nexus_boot_framebuffer {
    uint64_t base, size;          /* size: pitch * height bytes */
    uint32_t pitch, width, height, bpp, format, reserved;
};
struct nexus_boot_info {
    uint64_t magic;
    uint32_t version, size;       /* size = sizeof(struct nexus_boot_info) of the writer */
    uint32_t source, flags;
    uint32_t memory_count, reserved;
    uint64_t rsdp;                /* ACPI RSDP, 0 = not provided (the kernel scans EBDA/0xE0000) */
    uint64_t memory_total;        /* bytes of usable RAM, including ranges the kernel ignores */
    struct nexus_boot_framebuffer framebuffer;
    struct nexus_boot_range memory[NEXUS_BOOT_MEMORY_MAX]; /* usable RAM, sorted and merged */
    char cmdline[NEXUS_BOOT_CMDLINE_MAX];                  /* NUL-terminated ASCII */
    struct nexus_boot_display display;                     /* added after version 1's first layout (size tells) */
    uint32_t region_count, region_flags;                   /* firmware memory map for diagnostics (diag.c) */
    struct nexus_boot_region regions[NEXUS_BOOT_REGIONS_MAX];
    /* added in wave 3 (size tells): loader entropy for the kernel CRNG (random.c random_add_bootloader; UEFI
     * EFI_RNG_PROTOCOL / RDSEED / RDRAND, BIOS: zboot's RDSEED/RDRAND/TSC through NEXUS_BIOS_HANDOFF); wiped after use */
    uint32_t rng_seed_size, rng_seed_flags;                /* bytes in rng_seed (0 = none); NEXUS_KASLR_* entropy sources */
    uint8_t rng_seed[64];
    char cmdline_refused[NEXUS_BOOT_CMDLINE_MAX];          /* Secure Boot: unsigned options the loader refused (logged) */
};
#define NEXUS_BOOT_INFO_V2_SIZE __builtin_offsetof(struct nexus_boot_info, rng_seed_size)   /* before wave 3 */
/* BIOS: what the compressed image's stub (zboot.c) hands to the kernel at this physical address: its entropy for the
 * CRNG and kernel.bin's built-in command line. boot_info.c copies it into boot_info and wipes it. */
#define NEXUS_BIOS_HANDOFF 0x9A00
#define NEXUS_BIOS_HANDOFF_MAGIC 0x3146484EU      /* "NHF1" */
struct nexus_bios_handoff {
    uint32_t magic, seed_size, seed_flags, reserved;
    uint8_t seed[64];
    char cmdline[NEXUS_BOOT_CMDLINE_MAX];          /* NUL-terminated (empty: none) */
};

/* KASLR (kaslr.c): the kernel image's boot-time virtual slide. The structure lives in the kernel's .data; zimage.py
 * finds it by its magic and records its offset in the version-2 header (kaslr_offset), the loaders write slide and
 * flags into the unpacked image after adding the slide to every relocation site (zimage.py's table), and start32
 * maps the image at KERNEL_VMA + slide. The slide is a 2 MiB multiple below NEXUS_KASLR_RANGE - NEXUS_KERNEL_LIMIT. */
#define NEXUS_KASLR_MAGIC 0x31524C53414B584EULL     /* "NXKASLR1" */
#define NEXUS_KASLR_ALIGN 0x200000ULL
#define NEXUS_KASLR_RANGE 0x40000000ULL             /* the image stays in the first GiB above KERNEL_VMA (one page directory) */
#define NEXUS_KASLR_RANDOM 1u        /* a random slide was applied */
#define NEXUS_KASLR_DISABLED 2u      /* `nokaslr` on the command line */
#define NEXUS_KASLR_FORCED 4u        /* `kaslr.slide=` (tests; refused under Secure Boot) */
#define NEXUS_KASLR_UEFI 8u          /* chosen by BOOTX64.EFI (else by the BIOS stub) */
#define NEXUS_KASLR_RDSEED 0x10u     /* entropy sources mixed in */
#define NEXUS_KASLR_RDRAND 0x20u
#define NEXUS_KASLR_EFI_RNG 0x40u
#define NEXUS_KASLR_TSC 0x80u
#define NEXUS_KASLR_WEAK 0x100u      /* no hardware or firmware random source: TSC jitter only */
struct nexus_kaslr_info {
    uint64_t magic;
    uint64_t slide;                  /* virtual slide of the whole image (2 MiB multiple); 0 = the linked addresses */
    uint32_t flags, slots;           /* NEXUS_KASLR_*; how many slides the loader chose from */
    uint8_t build_sha256[32];        /* zimage.py: SHA-256 of the unrelocated .text + .rodata (hibernation identity) */
    uint64_t text_start, rodata_end; /* link-time bounds (pointers: relocated at boot like every other one) */
};
#define NEXUS_BOOT_INFO_V1_SIZE __builtin_offsetof(struct nexus_boot_info, display)

/* Header embedded in kernel.bin (entry.asm, 8-byte aligned within the first 64 KiB) that the UEFI
 * loader locates by its magic. The kernel is linked in the higher half (KERNEL_VMA + physical); every
 * address here is physical, and start64 runs at its physical address on the firmware's identity map.
 * Version 1: kernel.bin is the flat image itself (entry.asm's header; out/kernel-flat.bin).
 * Version 2: kernel.bin is a compressed image (zimage.py): zboot.asm's header and BIOS stub, then the flat image as
 * one raw DEFLATE stream; loaders unpack it to load_address (uefi/bootx64.c, zboot.c) and check its CRC-32. */
#define NEXUS_KERNEL_MAGIC 0x34364C4E524B584EULL  /* "NXKRNL64" */
#define NEXUS_KERNEL_HEADER_V1_SIZE 48
#define NEXUS_KERNEL_HEADER_V2_SIZE 88   /* the version-2 fields up to reserved[]; KASLR and the built-in command line follow */
#define NEXUS_KERNEL_LIMIT 0x800000ULL  /* the image plus BSS end below 8 MiB (linker.ld; OVMF keeps 8 MiB.. for itself) */
#define NEXUS_ZIMAGE_DEFLATE 1          /* version 2 method: raw DEFLATE (RFC 1951) */
struct nexus_kernel_header {
    uint64_t magic;
    uint32_t version, header_size;
    uint64_t load_address;        /* 0x100000: where kernel.bin (version 2: the unpacked image) must be placed */
    uint64_t entry64;             /* start64 (physical): 64-bit entry, RDI = boot info */
    uint64_t memory_end;          /* __bss_end (physical): the image plus BSS must fit [load_address, memory_end) */
    uint64_t trampoline;          /* AP real-mode start page the kernel will use */
    /* version 2 only (header_size >= sizeof): the compressed image */
    uint64_t entry32;             /* start32 (physical) of the unpacked image: the BIOS entry */
    uint32_t file_size;           /* bytes of kernel.bin */
    uint32_t payload_offset, payload_size;   /* the DEFLATE stream within kernel.bin */
    uint32_t image_size, image_crc32;        /* the unpacked flat image at load_address, its CRC-32 */
    uint32_t method;              /* NEXUS_ZIMAGE_DEFLATE */
    uint32_t reserved[2];
    /* header_size >= sizeof (wave 3 M2/M3; a shorter version-2 header boots without KASLR and built-in command line) */
    uint32_t kaslr_offset;        /* struct nexus_kaslr_info within the unpacked image (0: the kernel has none) */
    uint32_t reloc_offset, reloc_size;   /* relocation table within kernel.bin (raw DEFLATE; zimage.py) */
    uint32_t reloc_bytes, reloc_crc32;   /* unpacked: u32 count64, u32 count32, count64 + count32 u32 image offsets */
    uint32_t cmdline_offset;      /* built-in command line within kernel.bin (NEXUS_BOOT_CMDLINE_MAX bytes, NUL-padded;
                                     covered by the kernel signature), 0 = none */
};

#ifdef NEXUS_NATIVE64
extern struct nexus_boot_info boot_info;
void boot_info_init(void);
void boot_info_print(void);
/* Kernel command line (UEFI: CMDLINE.TXT on the ESP / shell arguments; QEMU: fw_cfg
 * opt/nexus/cmdline on either path). boot_option("noioapic") matches a whole word. */
bool boot_option(const char* word);
bool boot_secure_boot(void);       /* UEFI firmware reported SecureBoot=1 */
bool boot_kernel_verified(void);   /* the loader verified KERNEL.BIN's signature */
uint32_t boot_option_number(const char* prefix);   /* "name=123" given as prefix "name=": 123, absent/invalid: 0 */
bool boot_value(const char* key, char* value, unsigned size);   /* "root=PARTUUID=..." -> value of key=, false if absent */
#endif
#endif
