"""Compare the optional host library against the Python filesystem routines."""
import filecmp
import importlib.util
import os
from pathlib import Path
import random
import struct
import tempfile
import unittest
from unittest.mock import patch


def load(name):
    path = Path(__file__).resolve().parents[1] / (name + '.py')
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class FilesystemTests(unittest.TestCase):
    def test_relative_library_path_is_rejected(self):
        with patch.dict(os.environ, NEXUS_FS_NATIVE='local.dll'):
            with self.assertRaisesRegex(ValueError, 'absolute path'):
                load('ext4lib')

    def test_python_only(self):
        with patch.dict(os.environ, NEXUS_FS_NATIVE=''):
            fs = load('ext4lib')
        self.assertIsNone(fs._native)
        self.assertEqual(fs.crc32c(0xFFFFFFFF, b'123456789'), 0x1CF96D7C)

    def test_free_clusters_excludes_reserved_entries_and_padding(self):
        with patch.dict(os.environ, NEXUS_FS_NATIVE=''):
            modules = [load('fatput')]
        if os.environ.get('NEXUS_FS_NATIVE'):
            modules.append(load('fatput'))
            self.assertIsNotNone(modules[-1]._native)
        for module in modules:
            fs = module.Fat32.__new__(module.Fat32)
            fs.nclusters = 6
            fs.fat = bytearray(struct.pack('<9I', 0, 0, 0, 0xF0000000, 3, 1, 0xFFFFFF7, 0xFFFFFFF, 0))
            self.assertEqual(fs.free_clusters(), 2)
            fs.fat_set(4, 0)
            self.assertEqual(fs.free_clusters(), 3)


@unittest.skipUnless(os.environ.get('NEXUS_FS_NATIVE'), 'set NEXUS_FS_NATIVE')
class NativeFilesystemTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.native = load('ext4lib')
        with patch.dict(os.environ, NEXUS_FS_NATIVE=''):
            cls.reference = load('ext4lib')

    def test_seeds_tails_and_chaining(self):
        rng = random.Random(42)
        self.assertIsNotNone(self.native._native)
        for size in [*range(40), 255, 256, 1020, 4084, 4095, 4096, 4097]:
            data = rng.randbytes(size)
            for seed in (0, 0xFFFFFFFF, rng.getrandbits(32)):
                with self.subTest(size=size, seed=seed):
                    expected = self.reference.crc32c(seed, data)
                    self.assertEqual(self.native._native.crc32c(seed, data), expected)
                    self.assertEqual(self.native.crc32c(seed, bytearray(data)), expected)
                    part = self.native.crc32c(seed, data[:4])
                    self.assertEqual(self.native.crc32c(part, memoryview(data)[4:]), expected)

    def test_directory_keys(self):
        rng = random.Random(123)
        for size in [*range(40), 63, 64, 65, 127, 128, 129, 254, 255]:
            name = rng.randbytes(size)
            for version in range(6):
                for seed in (None, (0, 0, 0, 0), (0xFFFFFFFF, 3, 0, 7)):
                    with self.subTest(size=size, version=version, seed=seed):
                        self.assertEqual(self.native.dirhash(name, version, seed),
                                         self.reference.dirhash(name, version, seed))

    def test_bitmap_ranges(self):
        for data in (b'\xff\xff\xff', b'\x00\x00\x00', b'\xf7\xff\xfe'):
            bitmap = bytearray(data)
            for end in range(25):
                for start in range(end + 2):
                    expected = self.reference.Writer._find_zero(bitmap, start, end)
                    self.assertEqual(self.native.Writer._find_zero(bitmap, start, end), expected)
            self.assertEqual(bitmap, data)

    def test_fat_allocation(self):
        native = load('fatput')
        with patch.dict(os.environ, NEXUS_FS_NATIVE=''):
            reference = load('fatput')
        rng = random.Random(19)
        for size in (1, 17, 129, 1024):
            entries = [rng.choice((0, 0, 0x0FFFFFF7, 0x0FFFFFFF)) | rng.getrandbits(4) << 28
                       for _ in range(size)]
            free = sum(1 for v in entries if v & 0x0FFFFFFF == 0)
            table = struct.pack(f'<{size + 4}I', 0, 0, *entries, 0, 0)
            for hint in (2, 2 + size // 2, 2 + size):
                for n in (0, 1, free, free + 1, size + 1):
                    results = []
                    for module in (reference, native):
                        fs = module.Fat32.__new__(module.Fat32)
                        fs.nclusters, fs.next_free = size, hint
                        fs.fat = bytearray(table)
                        fs.cl_bytes = 512
                        writes = []
                        fs.cl_off = lambda c: c * 512
                        fs.wr = lambda offset, data: writes.append((offset, data))
                        if n > free:
                            with self.assertRaisesRegex(SystemExit, 'FAT32 volume full'):
                                fs.alloc(n)
                            self.assertEqual((fs.fat, fs.next_free, writes), (table, hint, []))
                        else:
                            first = fs.alloc(n)
                            chain = fs.chain(first) if first else []
                            self.assertEqual(len(chain), n)
                            results.append((first, chain, fs.next_free, bytes(fs.fat), writes))
                    if n <= free:
                        self.assertEqual(results[0], results[1])

    def test_fat_chain(self):
        native = self.native._native
        # The last link is beyond the initial output buffer. Include high bits
        # on every cluster, and make the last sector padding look allocated.
        size = 4097
        table = bytearray(struct.pack(f'<{size + 3}I', 0, 0,
                                      *(0xA0000000 | c for c in range(3, size + 2)),
                                      0xFFFFFFF8, 0x0FFFFFFF))
        self.assertEqual(native.chain(table, size, 2), list(range(2, size + 2)))
        self.assertEqual(native.chain(table, size, 0x0FFFFFFF), [])
        for tail in (0, 1, 2, 17, size + 1, size + 2, 0x0FFFFFF7):
            struct.pack_into('<I', table, (size + 1) * 4, tail)
            before = bytes(table)
            with self.assertRaisesRegex(ValueError, 'Invalid or cyclic FAT chain'):
                native.chain(table, size, 2)
            self.assertEqual(table, before)

    def test_fat_scans(self):
        native = self.native._native
        rng = random.Random(22)
        bad = 0x0FFFFFF7
        for size in (1, 2, 31, 1024, 8193):
            end = size + 2
            values = [rng.choice((0, 1, 2, end - 1, end, bad - 1, bad, bad + 1,
                                  0x0FFFFFFF, rng.randrange(end))) for _ in range(size)]
            # Invalid reserved entries and padding must never appear in either scan.
            table = bytearray(struct.pack('<II', 1, 1))
            for value in values:
                table.extend(struct.pack('<I', value | rng.getrandbits(4) << 28))
            table.extend(struct.pack('<I', 1))
            claimed = bytearray(rng.randrange(3) for _ in range(end))
            before = bytes(table), bytes(claimed)
            invalid = [c for c, v in enumerate(values, 2)
                       if v != 0 and v < bad and not 2 <= v < end]
            lost = [c for c, v in enumerate(values, 2)
                    if not claimed[c] and v not in (0, bad)]
            self.assertEqual(list(native.invalid_clusters(table, size)), invalid)
            self.assertEqual(list(native.lost_clusters(table, claimed)), lost)
            self.assertEqual((table, claimed), before)

    def test_image_matches_python(self):
        with tempfile.TemporaryDirectory() as tmp:
            paths = [Path(tmp) / name for name in ('python.img', 'rust.img')]
            for fs, path in zip((self.reference, self.native), paths):
                # Keep generation numbers and superblock times identical.
                with patch('os.urandom', side_effect=lambda n: bytes(range(n))), \
                        patch('time.time', return_value=1700000000):
                    fs.mkfs(path, 16 << 20, base=0, uuid=bytes(range(16)),
                            hash_seed=bytes(reversed(range(16))), now=1700000000)
                    # Force an indexed directory with multibyte names and a partial final leaf.
                    writer = fs.Writer(path, base=0)
                    try:
                        entries = [(b'lost+found', fs.LOST_FOUND_INO, 2)]
                        for i in range(256):
                            ino = writer.make_file(b'x', 1, 0o644, times_ns=1700000000 * 10**9)
                            entries.append((f'file-{i}-é'.encode(), ino, 1))
                        writer.rewrite_directory(fs.ROOT_INO, entries)
                    finally:
                        writer.close()
                checker = self.reference.Checker(path, base=0)
                try:
                    self.assertEqual(checker.run(), [])
                finally:
                    checker.fs.close()
            self.assertTrue(filecmp.cmp(*paths, shallow=False))


if __name__ == '__main__':
    unittest.main()
