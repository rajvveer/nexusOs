"""Grow disk.img safely, moving FAT beyond the fixed NPFS/persistence region.

Usage: python -I storage.py [size-in-MiB=1024] [disk.img]
Existing files are migrated; a nonempty or corrupt filesystem is never formatted.
"""
from pathlib import Path
import ctypes
import hashlib
import importlib.util
import os
import struct
import sys

ROOT = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('fatput', ROOT / 'userland/fatput.py')
fatput = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fatput)
BASE = fatput.DATA_LBA * 512


def sparse(file):
    if os.name == 'nt':
        import msvcrt
        returned = ctypes.c_ulong()
        kernel = ctypes.WinDLL('kernel32', use_last_error=True)
        kernel.DeviceIoControl.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_void_p,
                                          ctypes.c_ulong, ctypes.c_void_p, ctypes.c_ulong,
                                          ctypes.c_void_p, ctypes.c_void_p]
        if not kernel.DeviceIoControl(msvcrt.get_osfhandle(file.fileno()), 0x900C4,
                                      None, 0, None, 0, ctypes.byref(returned), None):
            raise ctypes.WinError(ctypes.get_last_error())


def digest(path):
    with open(path, 'rb') as file:
        return hashlib.file_digest(file, 'sha256').digest()


def migrate(src, dst, source_dir, target_dir):
    for name, _, _, entry, _ in src.named_entries(source_dir):
        if entry[0] == 0: break
        if entry[0] == 0xE5 or entry[11] == 0x0F or entry[11] & 8: continue
        if entry[:1] == b'.': continue
        first = (struct.unpack_from('<H', entry, 20)[0] << 16) | struct.unpack_from('<H', entry, 26)[0]
        if entry[11] & 0x10:
            child = dst.mkdir_name(target_dir, name, entry)
            migrate(src, dst, first, child)
            continue
        size = struct.unpack_from('<I', entry, 28)[0]
        target_first = dst.alloc((size + dst.cl_bytes - 1) // dst.cl_bytes)
        source_chain = iter(src.chain(first)) if size else iter(())
        pending = bytearray()
        remaining = size
        for cluster in dst.chain(target_first) if size else ():
            count = min(remaining, dst.cl_bytes)
            while len(pending) < count:
                try: source_cluster = next(source_chain)
                except StopIteration: raise ValueError('source file has a truncated cluster chain')
                pending += src.rd(src.cl_off(source_cluster), src.cl_bytes)
            dst.wr(dst.cl_off(cluster), pending[:count])
            del pending[:count]
            remaining -= count
        dst.create_entry(target_dir, name, entry[11], target_first, size, entry)
    dst.flush_fat()


def grow(path, size_mib):
    fatput.main(['fatput', path, 'grow', str(size_mib)])


def ensure(path):
    fatput.main(['fatput', path, 'grow', '--ensure'])


if __name__ == '__main__' and len(sys.argv) > 1 and sys.argv[1] == '--ensure':
    ensure(sys.argv[2] if len(sys.argv) > 2 else ROOT / 'disk.img')
elif __name__ == '__main__':
    grow(sys.argv[2] if len(sys.argv) > 2 else ROOT / 'disk.img',
         int(sys.argv[1]) if len(sys.argv) > 1 else 1024)
