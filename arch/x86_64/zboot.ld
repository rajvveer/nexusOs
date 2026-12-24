/* The BIOS stub of the compressed kernel image (zboot.asm, zboot.c): runs at ZBASE (16 MiB) after copying itself
 * there. zimage.py turns this ELF into the first bytes of kernel.bin: everything up to zboot_end, BSS included as
 * zeros (the DEFLATE payload follows, so no section may live past zboot_end). */
OUTPUT_FORMAT(elf32-i386)
ENTRY(zboot_start)
SECTIONS {
    . = 0x1000000;
    .text : { KEEP(*(.zentry)) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.*) }
    .bss : { *(.bss .bss.*) *(COMMON) }
    . = ALIGN(16);
    zboot_end = .;
    /DISCARD/ : { *(.eh_frame*) *(.comment*) *(.note*) }
}
