"""Kernel symbol lookup from an ELF64 symtab (no binutils needed).
usage: python -I tests/conformance/ksym.py KERNEL_ELF ADDR [ADDR ...]   or import: Symbols(path).name(addr)"""
import bisect
import struct
import sys


class Symbols:
    def __init__(self, path):
        data = open(path, 'rb').read()
        shoff, = struct.unpack_from('<Q', data, 0x28)
        shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 0x3A)
        sections = [struct.unpack_from('<IIQQQQIIQQ', data, shoff + i * shentsize) for i in range(shnum)]
        syms = []
        for sec in sections:
            if sec[1] != 2:   # SHT_SYMTAB
                continue
            strtab = sections[sec[6]]
            stroff = strtab[4]
            for off in range(sec[4], sec[4] + sec[5], 24):
                name, info, other, shndx, value, size = struct.unpack_from('<IBBHQQ', data, off)
                if (info & 15) not in (0, 2) or not value or not name:
                    continue
                end = data.index(b'\0', stroff + name)
                syms.append((value, size, data[stroff + name:end].decode('latin-1')))
        syms.sort()
        self.addrs = [s[0] for s in syms]
        self.syms = syms

    def name(self, addr):
        i = bisect.bisect_right(self.addrs, addr) - 1
        if i < 0:
            return hex(addr)
        value, size, name = self.syms[i]
        return f'{name}+0x{addr - value:x}'


if __name__ == '__main__':
    s = Symbols(sys.argv[1])
    for a in sys.argv[2:]:
        print(a, s.name(int(a, 16)))
