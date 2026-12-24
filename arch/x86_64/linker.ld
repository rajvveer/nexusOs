OUTPUT_FORMAT(elf64-x86-64)
ENTRY(start32)
/* Higher-half kernel (-mcmodel=kernel): linked at KERNEL_VMA + physical, loaded at physical 0x100000.
 * entry.asm's 32-bit boot code uses physical addresses (PA()). Keep in sync with native.h/entry.asm. */
KERNEL_VMA = 0xFFFFFFFF80000000;
SECTIONS {
    . = KERNEL_VMA + 0x100000;
    __text_start = .;
    .text : AT(ADDR(.text) - KERNEL_VMA) { KEEP(*(.entry)) *(.text .text.*) }
    . = ALIGN(4096);
    __text_end = .;
    __rodata_start = .;
    .rodata : AT(ADDR(.rodata) - KERNEL_VMA) { *(.rodata .rodata.*) }
    . = ALIGN(4096);
    __rodata_end = .;
    .data : AT(ADDR(.data) - KERNEL_VMA) { *(.data .data.*) }
    . = ALIGN(4096);
    /* /proc/kallsyms table (procext.c; gen_kallsyms.py). Placed after .data so adding it never moves a text/rodata/
     * data symbol; the only symbols it shifts are in .bss (by a page-aligned, known amount the generator corrects). */
    __kallsyms_start = .;
    .kallsyms : AT(ADDR(.kallsyms) - KERNEL_VMA) { KEEP(*(.kallsyms)) }
    . = ALIGN(4096);
    __kallsyms_end = .;
    __bss_start = .;
    .bss (NOLOAD) : AT(ADDR(.bss) - KERNEL_VMA) { *(.bss .bss.*) *(COMMON) }
    . = ALIGN(4096);
    __bss_end = .;
    /* protect_kernel() gives text/rodata, data/BSS and the boot-stack guard 4 KiB permissions through the
     * four page tables covering the first 8 MiB (kernel.c); text, rodata and the image's BSS all lie there.
     * Below 16 MiB nothing else uses RAM (the page pool starts there); the UEFI loader reserves
     * [0x100000, __bss_end - KERNEL_VMA) and keeps its own buffers out of [0x100000, NEXUS_KERNEL_LIMIT = 8 MiB)
     * (boot_info.h, uefi/bootx64.c: OVMF keeps memory from 8 MiB for itself), build.py checks the same bound.
     * kernel.bin is the compressed image of this layout (zimage.py; the BIOS stub runs at 16 MiB). */
    ASSERT(__rodata_end - KERNEL_VMA <= 0x800000, "kernel text/rodata exceed the 4 KiB-protected first 8 MiB")
    ASSERT(kernel_stack_guard - KERNEL_VMA < 0x800000, "boot stack guard page must lie in the first 8 MiB")
    ASSERT(__bss_end - KERNEL_VMA <= 0x800000, "kernel image and BSS exceed 8 MiB (boot_info.h NEXUS_KERNEL_LIMIT)")
    /DISCARD/ : { *(.eh_frame*) *(.comment*) *(.note*) }
}
