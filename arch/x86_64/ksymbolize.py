"""Symbolize kernel addresses in a NexusOS serial log, with the boot's KASLR slide taken into account.

    python -I arch/x86_64/ksymbolize.py SERIAL.LOG [--elf out/kernel.elf] [--slide 0x...]

The kernel runs at its link address + the slide its loader chose (kaslr.c): the boot log says
"[64] KASLR ... slide=0x...", an uncontained kernel fault "[64] KERNEL_OFFSET 0x...". Every kernel-image address on a
"KERNEL_FAULT ... rip=", "KERNEL_STACK" or "!KR:" line (and any 0xFFFFFFFF8xxxxxxx word) is printed with
symbol+offset from kernel.elf (link addresses), after subtracting the slide in effect for that boot (a log may hold
several boots: each "[64] KASLR" line starts a new one).
"""
from pathlib import Path
import argparse
import bisect
import re
import struct
import sys

HERE = Path(__file__).resolve().parent
KERNEL_VMA = 0xFFFFFFFF80000000


def symbols(elf_path):
    elf = Path(elf_path).read_bytes()
    shoff, = struct.unpack_from('<Q', elf, 0x28); shentsize, shnum, _ = struct.unpack_from('<HHH', elf, 0x3A)
    sections = [struct.unpack_from('<IIQQQQIIQQ', elf, shoff + i * shentsize) for i in range(shnum)]
    table = []
    for s in sections:
        if s[1] != 2: continue   # SHT_SYMTAB
        strings = sections[s[6]][4]
        for k in range(s[5] // 24):
            name, info, _, shndx, value, size = struct.unpack_from('<IBBHQQ', elf, s[4] + k * 24)
            if shndx and name and info & 0xF in (1, 2) and value >= KERNEL_VMA:
                table.append((value, size, elf[strings + name:elf.index(b'\0', strings + name)].decode(errors='replace')))
    table.sort()
    return table


def lookup(table, starts, address):
    i = bisect.bisect_right(starts, address) - 1
    if i < 0: return None
    value, size, name = table[i]
    if size and address >= value + size and address - value > 0x10000: return None
    return f'{name}+{address - value:#x}'


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('log', type=Path); ap.add_argument('--elf', type=Path, default=HERE / 'out/kernel.elf')
    ap.add_argument('--slide', help='override the slide (hex)')
    a = ap.parse_args(argv)
    table = symbols(a.elf); starts = [t[0] for t in table]
    slide = int(a.slide, 16) if a.slide else 0
    found = 0
    for line in a.log.read_text(errors='replace').splitlines():
        if not a.slide:
            m = re.search(r'\[64\] KASLR .*?slide=(0x[0-9A-Fa-f]+)', line) or re.search(r'\[64\] KERNEL_OFFSET (0x[0-9A-Fa-f]+)', line)
            if m: slide = int(m.group(1), 16)
        notes = []
        for word in re.findall(r'0x[Ff]{8}[89A-Fa-f][0-9A-Fa-f]{7}\b', line):
            address = int(word, 16)
            if address < KERNEL_VMA: continue
            where = lookup(table, starts, address - slide)
            if where: notes.append(f'{word}={where}'); found += 1
        print(line + (f'    <- {", ".join(notes)} (slide {slide:#x})' if notes else ''))
    print(f'[ksymbolize] {found} kernel address(es) symbolized', file=sys.stderr)
    return 0


if __name__ == '__main__':
    sys.exit(main())
