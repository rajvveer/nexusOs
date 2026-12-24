; NexusOS compressed kernel image (kernel.bin, header version 2; zimage.py builds it): the BIOS entry stub.
;
; kernel.bin = this stub (zboot.asm + zboot.c, linked at ZBASE by zboot.ld) | the version-2 header below |
;              the flat kernel image as one raw DEFLATE stream (payload_offset/payload_size).
; BIOS stage 2 (boot/boot2.asm, unchanged) loads kernel.bin at LOAD = 0x100000 and jumps there in 32-bit protected mode
; (flat segments, interrupts off). The stub copies the whole file to ZBASE (out of the way of the unpacked kernel),
; continues there, unpacks the kernel to LOAD (zboot_main: bounds-checked inflate + CRC-32) and jumps to the kernel's
; start32 with the same register state stage 2 gives a flat kernel. The UEFI loader (uefi/bootx64.c) never runs this
; code: it reads the header and unpacks the payload itself.
bits 32
ZBASE equ 0x1000000                     ; 16 MiB: above NEXUS_KERNEL_LIMIT (boot_info.h), within any PC's RAM
LOAD equ 0x100000
STACK_TOP equ 0x90000                   ; stage 2's stack (conventional memory below the EBDA)
section .zentry
global zboot_start, zboot_header
extern zboot_main
zboot_start:                            ; at LOAD: only absolute addresses of the LOAD copy, no linked ones
    cli
    cld
    mov ecx, [LOAD + (zboot_file_size - zboot_start)]
    cmp ecx, ZBASE - LOAD               ; the copy may not overlap itself
    ja .stop
    mov esi, LOAD
    mov edi, ZBASE
    add ecx, 3
    shr ecx, 2
    rep movsd
    mov eax, zboot_high                 ; linked address: continue in the copy
    jmp eax
.stop:
    hlt
    jmp .stop

align 8
zboot_header:                           ; struct nexus_kernel_header, version 2 (boot_info.h); zimage.py fills it
    dq 0x34364C4E524B584E               ; "NXKRNL64"
    dd 2, zboot_header_end - zboot_header
    dq LOAD                             ; load_address
    dq 0                                ; entry64
    dq 0                                ; memory_end
    dq 0                                ; trampoline
    dq 0                                ; entry32
zboot_file_size:
    dd 0                                ; file_size
    dd 0, 0                             ; payload_offset, payload_size
    dd 0, 0                             ; image_size, image_crc32
    dd 1                                ; method: raw DEFLATE
    dd 0, 0                             ; reserved
    dd 0                                ; kaslr_offset
    dd 0, 0, 0, 0                       ; reloc_offset, reloc_size, reloc_bytes, reloc_crc32
    dd 0                                ; cmdline_offset
zboot_header_end:
align 8
    db 'NXCMDLN1'                       ; the built-in command line (zimage.py fills it; covered by the kernel signature)
zboot_cmdline:
    times 256 db 0

zboot_high:
    mov esp, STACK_TOP
    push zboot_header
    call zboot_main                     ; returns the kernel's start32 (physical), 0 on failure
    add esp, 4
    test eax, eax
    jz .halt
    jmp eax
.halt:
    cli
    hlt
    jmp .halt
