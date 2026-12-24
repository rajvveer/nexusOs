"""Compressed NexusOS kernel image (kernel.bin, NXKRNL64 header version 2).

    build.py build      calls build(): compiles the BIOS stub (zboot.asm + zboot.c -> out/zboot.bin), packs
                        out/kernel-flat.bin (the flat image the linker produced) into out/kernel.bin
    python -I zimage.py info   KERNEL.BIN               header fields, sizes, margins
    python -I zimage.py unpack KERNEL.BIN FLAT.BIN      the flat image again (checks the CRC-32)
    python -I zimage.py relocs KERNEL.BIN               the KASLR relocation table's counts
    python -I zimage.py cmdline KERNEL.BIN ["TEXT"]     show / set the built-in command line (sign the file afterwards:
                                                        under Secure Boot only a signed built-in line is trusted fully)

Layout of kernel.bin (version 2; boot_info.h struct nexus_kernel_header):
    [0, stub)       zboot.bin: 32-bit BIOS entry at 0x100000 (copies itself to 16 MiB, unpacks, applies the KASLR slide,
                    jumps to start32) with the version-2 header (8-byte aligned, first 64 KiB) that the UEFI loader also
                    reads, and the built-in command line (NEXUS_BOOT_CMDLINE_MAX bytes, cmdline_offset)
    [payload ...)   the flat image (out/kernel-flat.bin) as one raw DEFLATE stream (RFC 1951, zlib level 9)
    [relocs ...)    the KASLR relocation table as raw DEFLATE: u32 count64, u32 count32, then the image offsets of every
                    absolute 64-bit and sign-extended 32-bit relocation whose value points into the image, each list
                    ascending as ULEB128 deltas (from 0) (kaslr.py, from out/kernel-relocs.elf, checked to be byte-identical
                    to kernel-flat.bin)
Every boot path loads this file: BIOS floppy / El Torito / BIOS boot partition (stage 2 loads it at 0x100000 as it
loaded the flat image) and UEFI (uefi/bootx64.c unpacks it itself after verifying the signature over these bytes).
Version 1 (a flat image, out/kernel-flat.bin) still boots on both paths (without KASLR).
The flat image's struct nexus_kaslr_info (kaslr.c, magic NXKASLR1) gets the SHA-256 of its unrelocated text + rodata
(the hibernation identity that every slide shares); its offset is the header's kaslr_offset.
"""
from pathlib import Path
import hashlib
import importlib.util
import os
import struct
import sys
import zlib

MAGIC = 0x34364C4E524B584E          # "NXKRNL64"
KASLR_MAGIC = b'NXKASLR1'
LOAD = 0x100000
ZBASE = 0x1000000                    # zboot.asm / zboot.ld
KERNEL_LIMIT = 0x800000              # boot_info.h NEXUS_KERNEL_LIMIT: image + BSS end below 8 MiB
KERNEL_VMA = 0xFFFFFFFF80000000
CMDLINE_MAX = 256                    # NEXUS_BOOT_CMDLINE_MAX
V1_SIZE = 48
V2_BASE = struct.Struct('<QIIQQQQQIIIIIIII')        # the version-2 fields up to reserved[] (88 bytes)
V2 = struct.Struct('<QIIQQQQQIIIIIIIIIIIIII')       # + kaslr_offset, reloc_offset/size/bytes/crc32, cmdline_offset (112)
NAMES = ('magic', 'version', 'header_size', 'load', 'entry64', 'memory_end', 'trampoline', 'entry32', 'file_size', 'payload_offset',
         'payload_size', 'image_size', 'image_crc32', 'method', 'reserved0', 'reserved1', 'kaslr_offset', 'reloc_offset', 'reloc_size',
         'reloc_bytes', 'reloc_crc32', 'cmdline_offset')
METHOD_DEFLATE = 1


def find_header(data):
    """(offset, fields) of the first NXKRNL64 header in the first 64 KiB (8-byte aligned), as the loaders scan."""
    for at in range(0, min(len(data) - V1_SIZE + 1, 0x10000), 8):
        if struct.unpack_from('<Q', data, at)[0] == MAGIC:
            version, size = struct.unpack_from('<II', data, at + 8)
            if version == 2:
                if size < V2_BASE.size or at + V2_BASE.size > len(data): raise ValueError('truncated version-2 header')
                full = size >= V2.size and at + V2.size <= len(data)
                fields = dict(zip(NAMES, (V2 if full else V2_BASE).unpack_from(data, at)))
                if not full: fields.update(kaslr_offset=0, reloc_offset=0, reloc_size=0, reloc_bytes=0, reloc_crc32=0, cmdline_offset=0)
                return at, fields
            load, entry64, memory_end, trampoline = struct.unpack_from('<QQQQ', data, at + 16)
            return at, dict(version=version, header_size=size, load=load, entry64=entry64, memory_end=memory_end, trampoline=trampoline)
    raise ValueError('no NXKRNL64 header in the first 64 KiB')


def elf32_flat(elf, base):
    """The loaded bytes of an i386 ELF from `base` (BSS as zeros), e.g. zboot.elf -> zboot.bin."""
    if elf[:6] != b'\x7fELF\x01\x01': raise ValueError('expected a little-endian ELF32')
    entry, phoff = struct.unpack_from('<II', elf, 24)
    phentsize, phnum = struct.unpack_from('<HH', elf, 42)
    if entry != base: raise ValueError(f'stub entry {entry:#x} is not {base:#x}')
    image = bytearray()
    for i in range(phnum):
        kind, offset, vaddr, _, filesz, memsz, _, _ = struct.unpack_from('<8I', elf, phoff + i * phentsize)
        if kind != 1 or not memsz: continue
        if vaddr < base or filesz > memsz: raise ValueError('stub segment outside its base')
        end = vaddr - base + memsz
        if end > len(image): image.extend(bytes(end - len(image)))
        image[vaddr - base:vaddr - base + filesz] = elf[offset:offset + filesz]
    return bytes(image)


def compress(flat):
    packer = zlib.compressobj(9, zlib.DEFLATED, -15, 9)
    return packer.compress(flat) + packer.flush()


def inflate(stream, size):
    unpacker = zlib.decompressobj(-15)
    data = unpacker.decompress(stream)
    if not unpacker.eof or len(data) != size: raise ValueError('DEFLATE stream does not unpack to the recorded size')
    return data


def kaslr_module():
    spec = importlib.util.spec_from_file_location('nexus_kaslr', Path(__file__).resolve().parent / 'uefi/kaslr.py')
    module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module); return module


def uleb_deltas(values):
    out, previous = bytearray(), 0
    for value in values:
        delta = value - previous; previous = value
        while True:
            byte = delta & 0x7F; delta >>= 7
            out.append(byte | (0x80 if delta else 0))
            if not delta: break
    return bytes(out)


def relocation_table(relocs_elf, flat):
    """(u32 count64, u32 count32, ULEB128 deltas) from the --emit-relocs link, which must be byte-identical to `flat`."""
    kaslr = kaslr_module()
    linked, base = kaslr.flat(relocs_elf)
    if base != LOAD or linked != flat: raise ValueError('kernel-relocs.elf does not match kernel-flat.bin: no KASLR table can be made')
    table, lo, _, size = kaslr.extract(relocs_elf)
    if lo != KERNEL_VMA + LOAD: raise ValueError('unexpected kernel image base in kernel-relocs.elf')
    wide = sorted(o for o, k in table.items() if k == 0); narrow = sorted(o for o, k in table.items() if k == 1)
    if any(o + 8 > len(flat) for o in wide) or any(o + 4 > len(flat) for o in narrow): raise ValueError('relocation outside the image')
    return struct.pack('<II', len(wide), len(narrow)) + uleb_deltas(wide) + uleb_deltas(narrow)


def kaslr_struct(flat):
    """Offset of the single struct nexus_kaslr_info (kaslr.c) in the flat image, 0 when the kernel has none."""
    first = flat.find(KASLR_MAGIC)
    if first < 0: return 0
    if first % 16 or flat.find(KASLR_MAGIC, first + 1) >= 0: raise ValueError('NXKASLR1 structure is not unique / aligned')
    return first


def with_identity(flat, offset):
    """The flat image with the SHA-256 of its unrelocated text + rodata stored in kaslr_info.build_sha256."""
    text_start, rodata_end = struct.unpack_from('<QQ', flat, offset + 56)
    begin, end = text_start - KERNEL_VMA - LOAD, rodata_end - KERNEL_VMA - LOAD
    if not (0 <= begin < end <= offset): raise ValueError('kaslr_info text/rodata bounds are wrong')
    image = bytearray(flat); image[offset + 24:offset + 56] = hashlib.sha256(flat[begin:end]).digest()
    return bytes(image)


def pack(stub, flat, relocs_elf=None, cmdline=''):
    """kernel.bin version 2 from the stub (zboot.bin) and the flat image (kernel-flat.bin); with relocs_elf (the
    --emit-relocs link of the same objects) the KASLR table is included. Returns (kernel.bin, flat image as packed)."""
    _, inner = find_header(flat)
    if inner['version'] != 1 or inner['load'] != LOAD: raise ValueError('kernel-flat.bin has no version-1 NXKRNL64 header at 0x100000')
    if inner['memory_end'] > KERNEL_LIMIT or inner['memory_end'] < LOAD + len(flat): raise ValueError('kernel image + BSS exceed 8 MiB')
    at, header = find_header(stub)
    if header['version'] != 2 or header['header_size'] < V2.size: raise ValueError('zboot.bin has no full version-2 header')
    cmdline_offset = stub.find(b'NXCMDLN1')
    if cmdline_offset < 0 or cmdline_offset % 8 or cmdline_offset + 8 + CMDLINE_MAX > len(stub): raise ValueError('zboot.bin has no command-line area')
    cmdline_offset += 8
    kaslr_offset = kaslr_struct(flat)
    relocs = b''
    if kaslr_offset:
        flat = with_identity(flat, kaslr_offset)
        if relocs_elf is not None: relocs = relocation_table(relocs_elf, (flat[:kaslr_offset + 24] + bytes(32) + flat[kaslr_offset + 56:]))
        else: kaslr_offset = 0   # no relocation table: the loaders cannot slide this image (it boots at the linked addresses)
    payload = compress(flat)
    offset = (len(stub) + 15) & ~15
    packed_relocs = compress(relocs) if relocs else b''
    reloc_offset = (offset + len(payload) + 15) & ~15 if relocs else 0
    total = reloc_offset + len(packed_relocs) if relocs else offset + len(payload)
    image = bytearray(stub.ljust(offset, b'\0') + payload)
    if relocs: image = image.ljust(reloc_offset, b'\0') + packed_relocs
    V2.pack_into(image, at, MAGIC, 2, V2.size, LOAD, inner['entry64'], inner['memory_end'], inner['trampoline'], LOAD,
                 total, offset, len(payload), len(flat), zlib.crc32(flat) & 0xFFFFFFFF, METHOD_DEFLATE, 0, 0,
                 kaslr_offset, reloc_offset, len(packed_relocs), len(relocs), zlib.crc32(relocs) & 0xFFFFFFFF if relocs else 0, cmdline_offset)
    image = set_cmdline(bytes(image), cmdline)
    if unpack(image) != flat: raise ValueError('compressed image does not round-trip')
    return image, flat


def set_cmdline(image, text):
    _, h = find_header(image)
    data = text.strip().encode('ascii')
    if len(data) >= CMDLINE_MAX or any(c < 0x20 or c > 0x7E for c in data): raise ValueError('built-in command line: printable ASCII, < 256 bytes')
    if not h.get('cmdline_offset'): raise ValueError('this kernel.bin has no built-in command line area')
    out = bytearray(image); out[h['cmdline_offset']:h['cmdline_offset'] + CMDLINE_MAX] = data.ljust(CMDLINE_MAX, b'\0')
    return bytes(out)


def get_cmdline(image):
    _, h = find_header(image)
    if not h.get('cmdline_offset'): return None
    return image[h['cmdline_offset']:h['cmdline_offset'] + CMDLINE_MAX].split(b'\0')[0].decode('ascii')


def unpack(image):
    """The flat image of a version-2 kernel.bin (version 1: the file itself), after the same checks the loaders make."""
    _, h = find_header(image)
    if h['version'] == 1: return image
    if h['method'] != METHOD_DEFLATE or h['file_size'] != len(image) or h['payload_offset'] + h['payload_size'] > len(image):
        raise ValueError('inconsistent version-2 header')
    flat = inflate(image[h['payload_offset']:h['payload_offset'] + h['payload_size']], h['image_size'])
    if zlib.crc32(flat) & 0xFFFFFFFF != h['image_crc32']: raise ValueError('payload does not unpack to the recorded image')
    return flat


def relocations(image):
    """(64-bit sites, 32-bit sites) of a version-2 kernel.bin's KASLR table ([] [] without one)."""
    _, h = find_header(image)
    if h['version'] != 2 or not h['reloc_size']: return [], []
    table = inflate(image[h['reloc_offset']:h['reloc_offset'] + h['reloc_size']], h['reloc_bytes'])
    if zlib.crc32(table) & 0xFFFFFFFF != h['reloc_crc32']: raise ValueError('relocation table CRC-32 mismatch')
    wide, narrow = struct.unpack_from('<II', table)
    values, at = [], 8
    for count in (wide, narrow):
        previous = 0
        for _ in range(count):
            delta, shift = 0, 0
            while True:
                byte = table[at]; at += 1; delta |= (byte & 0x7F) << shift; shift += 7
                if not byte & 0x80: break
            previous += delta; values.append(previous)
    if at != len(table): raise ValueError('relocation table size mismatch')
    return values[:wide], values[wide:]


def slid(image, slide):
    """The unpacked image as a loader leaves it for `slide` (tests): every site + slide, kaslr_info.slide set."""
    _, h = find_header(image)
    flat = bytearray(unpack(image)); wide, narrow = relocations(image)
    for o in wide: struct.pack_into('<Q', flat, o, (struct.unpack_from('<Q', flat, o)[0] + slide) & (2 ** 64 - 1))
    for o in narrow: struct.pack_into('<I', flat, o, (struct.unpack_from('<I', flat, o)[0] + slide) & 0xFFFFFFFF)
    if h['kaslr_offset']: struct.pack_into('<Q', flat, h['kaslr_offset'] + 8, slide)
    return bytes(flat)


def build_stub(zig, nasm, here, out, run):
    """out/zboot.bin from zboot.asm + zboot.c (i686, freestanding, -O2) linked at ZBASE by zboot.ld."""
    run(nasm, '-f', 'elf32', here / 'zboot.asm', '-o', out / 'zboot_entry.o')
    run(zig, 'cc', '-target', 'x86-freestanding-none', '-mcpu=i686', '-std=c11', '-O2', '-ffreestanding', '-fno-builtin',
        '-fno-stack-protector', '-fno-pic', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '-mno-sse', '-mno-sse2',
        '-mno-mmx', '-msoft-float', '-Wall', '-Wextra', '-Werror', '-c', here / 'zboot.c', '-o', out / 'zboot.o')
    run(zig, 'ld.lld', '-m', 'elf_i386', '-T', here / 'zboot.ld', '--build-id=none', '-static', '-o', out / 'zboot.elf',
        out / 'zboot_entry.o', out / 'zboot.o')
    stub = elf32_flat((out / 'zboot.elf').read_bytes(), ZBASE)
    if len(stub) > 0x8000: raise ValueError(f'zboot.bin is {len(stub)} bytes (expected a few KiB)')
    (out / 'zboot.bin').write_bytes(stub)
    return stub


def build(zig, nasm, here, out, run, cmdline=''):
    """out/kernel-flat.bin -> out/kernel.bin (version 2, with the KASLR table from out/kernel-relocs.elf);
    kernel-flat.bin is rewritten with the build identity. The built-in command line: `cmdline`, else the environment's
    NEXUS_KERNEL_CMDLINE (empty by default). Returns (flat size, compressed size)."""
    cmdline = cmdline or os.environ.get('NEXUS_KERNEL_CMDLINE', '')
    stub = build_stub(zig, nasm, here, out, run)
    flat = (out / 'kernel-flat.bin').read_bytes()
    relocs = out / 'kernel-relocs.elf'
    image, flat = pack(stub, flat, relocs.read_bytes() if relocs.is_file() else None, cmdline)
    (out / 'kernel-flat.bin').write_bytes(flat)
    (out / 'kernel.bin').write_bytes(image)
    _, h = find_header(image)
    wide, narrow = relocations(image)
    print(f'[zimage] kernel.bin {len(image):,} B = stub {h["payload_offset"]:,} + DEFLATE {h["payload_size"]:,} '
          f'({h["payload_size"] / len(flat):.1%} of the {len(flat):,} B flat image) + KASLR table {h["reloc_size"]:,} B '
          f'({len(wide)} 64-bit + {len(narrow)} 32-bit sites); image + BSS end {h["memory_end"]:#x}, '
          f'{KERNEL_LIMIT - h["memory_end"]:,} B below the {KERNEL_LIMIT >> 20} MiB limit', flush=True)
    return len(flat), len(image)


def main(argv):
    if len(argv) >= 2 and argv[0] == 'info':
        data = Path(argv[1]).read_bytes(); at, h = find_header(data)
        print(f'{argv[1]}: header at {at:#x}', ', '.join(f'{k}={v:#x}' if isinstance(v, int) and v > 9 else f'{k}={v}' for k, v in h.items()))
        if h['version'] == 2:
            print(f'unpacks to {len(unpack(data)):,} bytes (CRC-32 ok); built-in command line: {get_cmdline(data)!r}')
        return 0
    if len(argv) == 3 and argv[0] == 'unpack':
        Path(argv[2]).write_bytes(unpack(Path(argv[1]).read_bytes())); return 0
    if len(argv) == 2 and argv[0] == 'relocs':
        wide, narrow = relocations(Path(argv[1]).read_bytes()); print(f'{len(wide)} 64-bit + {len(narrow)} 32-bit relocation sites'); return 0
    if len(argv) in (2, 3) and argv[0] == 'cmdline':
        path = Path(argv[1]); data = path.read_bytes()
        if len(argv) == 3: path.write_bytes(set_cmdline(data, argv[2])); data = path.read_bytes()
        print(repr(get_cmdline(data))); return 0
    print(__doc__); return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
