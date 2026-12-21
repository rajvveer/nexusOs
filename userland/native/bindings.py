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
_lib.ext4_find_zero.argtypes = (_buffer, _size, _size, _size)
_lib.ext4_find_zero.restype = ctypes.c_ssize_t


def crc32c(seed, data):
    return _lib.ext4_crc32c(seed, data, len(data))


def dirhash(name, version, seed):
    return divmod(_lib.ext4_dirhash(name, len(name), version, *seed), 1 << 32)


def count_free(table, clusters):
    # Skip the two reserved entries and leave sector padding out of the scan.
    entries = (ctypes.c_ubyte * (4 * clusters)).from_buffer(table, 8)
    return _lib.fat32_count_free(entries, len(entries))


def find_zero(bitmap, start, end):
    view = (ctypes.c_ubyte * len(bitmap)).from_buffer(bitmap)
    return _lib.ext4_find_zero(view, len(view), start, end)


if crc32c(0xFFFFFFFF, b'123456789') != 0x1CF96D7C:
    raise RuntimeError('ext4 CRC32C self-test failed')
