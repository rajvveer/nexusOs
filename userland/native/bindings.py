"""Host filesystem bindings. Only load the library selected by the caller."""
import ctypes
import os

path = os.environ['NEXUS_FS_NATIVE']
if not os.path.isabs(path):
    raise ValueError('NEXUS_FS_NATIVE requires an absolute path')

# Keep the GIL while borrowing mutable bitmaps and FATs without copying.
_lib = ctypes.PyDLL(path)
_u32, _size = ctypes.c_uint32, ctypes.c_size_t
_buffer = ctypes.POINTER(ctypes.c_ubyte)
_lib.ext4_crc32c.argtypes = (_u32, ctypes.c_char_p, _size)
_lib.ext4_crc32c.restype = _u32
_lib.ext4_dirhash.argtypes = (ctypes.c_char_p, _size) + (_u32,) * 5
_lib.ext4_dirhash.restype = ctypes.c_uint64
_lib.fat32_count_free.argtypes = (_buffer, _size)
_lib.fat32_count_free.restype = _size
_lib.fat32_next_invalid.argtypes = (_buffer, _size, _size)
_lib.fat32_next_invalid.restype = _size
_lib.fat32_next_lost.argtypes = (_buffer, _size, _size, _buffer)
_lib.fat32_next_lost.restype = _size
_lib.fat32_chain.argtypes = (_buffer, _size, _u32, ctypes.POINTER(_u32), _size)
_lib.fat32_chain.restype = ctypes.c_ssize_t
_lib.fat32_alloc.argtypes = (_buffer, _size, _size, ctypes.POINTER(_u32), _size)
_lib.fat32_alloc.restype = ctypes.c_bool
_lib.ext4_find_zero.argtypes = (_buffer, _size, _size, _size)
_lib.ext4_find_zero.restype = ctypes.c_ssize_t


def crc32c(seed, data):
    return _lib.ext4_crc32c(seed, data, len(data))


def dirhash(name, version, seed):
    return divmod(_lib.ext4_dirhash(name, len(name), version, *seed), 1 << 32)


def _entries(table, clusters):
    # Skip the two reserved entries and leave sector padding out of the scan.
    return (ctypes.c_ubyte * (4 * clusters)).from_buffer(table, 8)


def count_free(table, clusters):
    entries = _entries(table, clusters)
    return _lib.fat32_count_free(entries, len(entries))


def _matches(scan, entries, *args):
    # Resume after each hit so repairs to previous links cannot affect the scan.
    offset = 0
    while offset < len(entries) // 4:
        offset = scan(entries, len(entries), offset, *args)
        if offset >= len(entries) // 4:
            return
        yield offset + 2
        offset += 1


def invalid_clusters(table, clusters):
    return _matches(_lib.fat32_next_invalid, _entries(table, clusters))


def lost_clusters(table, claimed):
    clusters = len(claimed) - 2
    owners = (ctypes.c_ubyte * clusters).from_buffer(claimed, 2)
    return _matches(_lib.fat32_next_lost, _entries(table, clusters), owners)


def chain(table, clusters, first):
    if first >= 0x0FFFFFF8:
        return []
    if first < 2:
        raise ValueError("Invalid or cyclic FAT chain")
    entries = _entries(table, clusters)
    # Keep short walks to one call. For longer chains the first pass gives
    # the exact size, so scratch space never scales with the entire disk.
    out = (_u32 * 64)()
    while True:
        length = _lib.fat32_chain(entries, len(entries), first, out, len(out))
        if length < 0:
            raise ValueError("Invalid or cyclic FAT chain")
        if length <= len(out):
            return out[:length]
        out = (_u32 * length)()


def allocate(table, clusters, hint, count):
    if count > clusters:
        return None
    entries = _entries(table, clusters)
    out = (_u32 * count)()
    if _lib.fat32_alloc(entries, len(entries), hint, out, count):
        return out
    return None


def find_zero(bitmap, start, end):
    view = (ctypes.c_ubyte * len(bitmap)).from_buffer(bitmap)
    return _lib.ext4_find_zero(view, len(view), start, end)


if crc32c(0xFFFFFFFF, b'123456789') != 0x1CF96D7C:
    raise RuntimeError('ext4 CRC32C self-test failed')
