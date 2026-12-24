"""needed(path): the libraries a 64-bit ELF program or library asks for (DT_NEEDED), [] for anything else."""
import struct


def needed(path):
    with open(path, 'rb') as f: data = f.read()
    if data[:6] != b'\x7fELF\x02\x01': return []
    table, = struct.unpack_from('<Q', data, 32); size, count = struct.unpack_from('<HH', data, 54); loads = []; dynamic = None
    for i in range(count):
        kind, _, offset, address, _, length = struct.unpack_from('<IIQQQQ', data, table + i * size)
        if kind == 1: loads.append((address, offset, length))
        elif kind == 2: dynamic = (offset, length)
    if not dynamic: return []
    names = []; strings = None
    for at in range(dynamic[0], dynamic[0] + dynamic[1], 16):
        tag, value = struct.unpack_from('<qQ', data, at)
        if tag == 0: break
        if tag == 1: names.append(value)
        elif tag == 5: strings = value
    if not names: return []
    start = next(offset + strings - address for address, offset, length in loads if address <= strings < address + length)
    return [data[start + name:data.index(b'\0', start + name)].decode() for name in names]
