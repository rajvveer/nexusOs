"""Run with python -I tests/test_nexus_backup.py. All inputs live in temporary directories."""
import contextlib
import hashlib
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'arch' / 'x86_64'))
import nexus_backup as backup  # noqa: E402


class Backups(unittest.TestCase):
    def setUp(self):
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.base = Path(td.name)
        self.source, self.repo, self.cloud, self.out = (self.base / p for p in ('source', 'repo', 'cloud', 'out'))

    def cli(self, *args, code=0):
        proc = subprocess.run([sys.executable, '-I', '-X', 'utf8', str(Path(backup.__file__)), *map(str, args)],
                              capture_output=True, encoding='utf-8', cwd=self.base)
        self.assertEqual(proc.returncode, code, proc.stdout + proc.stderr)
        self.assertNotIn('Traceback', proc.stderr)
        return proc.stdout

    def test_versions_dedup_and_restore(self):
        self.source.mkdir()
        (self.source / 'empty').mkdir()
        (self.source / 'empty file').touch()
        file = self.source / 'résumé'
        data = b'a' * backup.BLOCK + bytes(backup.BLOCK) + b'end'
        file.write_bytes(data)
        first = backup.create(self.source, self.repo)
        self.assertEqual(first, backup.create(self.source, self.repo))
        self.assertEqual(len(list((self.repo / 'objects').iterdir())), 2)
        file.write_bytes(data[:-3] + b'new')
        second = backup.create(self.source, self.repo)
        self.assertEqual(backup.snapshots(self.repo), [first, second])
        self.assertEqual(len(list((self.repo / 'objects').iterdir())), 3)
        backup.verify(self.repo, [first, second])
        backup.restore(self.repo, first, self.out)
        self.assertTrue((self.out / 'empty').is_dir())
        self.assertEqual((self.out / 'empty file').read_bytes(), b'')
        self.assertEqual((self.out / file.name).read_bytes(), data)
        with self.assertRaises(ValueError):
            backup.restore(self.repo, second, self.out)
        self.assertEqual((self.out / file.name).read_bytes(), data)

    def test_cli_cloud_copy_restore_and_retry(self):
        self.source.write_bytes(b'v1')
        self.cli('create', '--source', self.source, '--repo', self.repo)
        self.assertFalse(self.cloud.exists())
        self.source.write_bytes(b'v2')
        self.cli('create', '--source', self.source, '--repo', self.repo, '--cloud', self.cloud)
        self.assertEqual(self.cli('list', '--repo', self.cloud), self.cli('list', '--repo', self.repo))
        ids = backup.snapshots(self.cloud)
        self.assertEqual(len(ids), 2)
        self.cli('verify', '--repo', self.cloud)
        self.cli('restore', '--repo', self.cloud, '--dest', self.out)
        self.assertEqual((self.out / self.source.name).read_bytes(), b'v2')
        self.cli('restore', '--repo', self.repo, '--dest', self.out, code=1)
        self.cli('restore', '--repo', self.cloud, '--dest', self.base / 'old', '--snapshot', ids[0])
        self.assertEqual((self.base / 'old' / self.source.name).read_bytes(), b'v1')
        obj = next((self.cloud / 'objects').iterdir())
        obj.unlink()
        self.cli('verify', '--repo', self.cloud, code=1)
        self.cli('sync', '--repo', self.repo, '--cloud', self.cloud)
        self.assertTrue(obj.exists())
        obj.write_bytes(b'xx')
        self.cli('sync', '--repo', self.repo, '--cloud', self.cloud, code=1)
        self.assertEqual(obj.read_bytes(), b'xx')

    def test_corruption(self):
        self.source.write_bytes(b'original')
        key = backup.create(self.source, self.repo)
        obj = next((self.repo / 'objects').iterdir())
        obj.write_bytes(b'damaged!')
        with self.assertRaisesRegex(ValueError, 'checksum'):
            backup.verify(self.repo, [key], self.cloud)
        self.assertFalse(backup.snapshots(self.cloud))
        with self.assertRaises(ValueError):
            backup.restore(self.repo, key, self.out)
        self.assertFalse(self.out.exists())
        (self.repo / 'snapshots' / (key + '.json')).write_bytes(b'{}')
        with self.assertRaisesRegex(ValueError, 'manifest checksum'):
            backup.manifest(self.repo, key)

    def test_untrusted_paths(self):
        backup.prepare(self.repo)
        for name in ('../escape', 'C:/Users/test', '/tmp/test', 'bad\\name', 'LPT1.txt', 'foo:bar', 'test.'):
            with self.subTest(name=name), self.assertRaises(ValueError):
                raw = backup.encode(dict(version=1, dirs=[], files=[dict(path=name, size=0, blocks=[])]))
                key = '20260101T120000000000Z-' + backup.digest(raw)
                (self.repo / 'snapshots' / (key + '.json')).write_bytes(raw)
                backup.restore(self.repo, key, self.out)
        self.assertFalse(self.out.exists())
        with self.assertRaises(ValueError):
            backup.manifest(self.repo, '../escape')
        with self.assertRaises(ValueError):
            backup.validate(dict(version=1, dirs=['Foo', 'foo'], files=[]))
        with self.assertRaises(ValueError):
            backup.validate(dict(version=1, dirs=[], files=[dict(path='a', size=1, blocks=['../foo'])]))

    def test_overlap(self):
        self.source.mkdir()
        self.cli('create', '--source', self.source, '--repo', self.source / 'repo', code=1)
        self.cli('create', '--source', self.source, '--repo', self.repo, '--cloud', self.source, code=1)
        self.assertFalse(self.repo.exists())

    def test_source_changed(self):
        self.source.mkdir()
        (self.source / 'original').write_bytes(b'original')
        publish = backup.publish

        def change(path, raw):
            publish(path, raw)
            (self.source / 'new').write_bytes(b'changed')

        with patch.object(backup, 'publish', side_effect=change), self.assertRaises(ValueError):
            backup.create(self.source, self.repo)
        self.assertEqual(backup.snapshots(self.repo), [])

    def test_busy_image(self):
        self.source.write_bytes(b'image')
        with self.source.open('r+b') as stream:
            if os.name != 'nt':
                import fcntl
                fcntl.lockf(stream, fcntl.LOCK_EX)
            self.cli('create', '--repo', self.repo, '--source', self.source, code=1)
        self.assertFalse(backup.snapshots(self.repo))

    def test_watch_retries_and_saves_changes(self):
        calls = []

        def wait(interval):
            calls.append(interval)
            if len(calls) == 3:
                raise KeyboardInterrupt
            self.source.write_bytes(str(len(calls)).encode())

        with patch.object(backup.time, 'sleep', side_effect=wait), contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(backup.main(['watch', '--repo', str(self.repo), '--source', str(self.source),
                                          '--interval', '7', '--cloud', str(self.cloud)]), 130)
        self.assertEqual(calls, [7, 7, 7])
        self.assertEqual(len(backup.snapshots(self.cloud)), 2)

    def check_documents(self):
        before = hashlib.sha256(self.source.read_bytes()).digest()
        self.cli('create', '--repo', self.repo, '--source', self.source, '--documents')
        self.assertEqual(before, hashlib.sha256(self.source.read_bytes()).digest())
        self.cli('restore', '--repo', self.repo, '--dest', self.out)
        self.assertEqual((self.out / 'Documents' / 'nested' / 'note.txt').read_bytes(), b'document')
        self.assertEqual([p.read_bytes() for p in (self.repo / 'objects').iterdir()], [b'document'])

    def test_ext4_documents(self):
        ext = backup.module(ROOT / 'userland' / 'ext4lib.py')
        ext.mkfs(str(self.source), size_bytes=16 << 20, base=0)
        fs = ext.Writer(str(self.source))
        try:
            fs.put_bytes(b'document', '/home/nexus/Documents/nested/note.txt')
            fs.put_bytes(b'unrelated', '/home/nexus/private')
        finally:
            fs.close()
        self.check_documents()

    def test_fat_documents(self):
        fat = backup.module(ROOT / 'userland' / 'fatput.py')
        with self.source.open('wb') as f:
            f.truncate(fat.LIMIT)
        fs = fat.Fat32(str(self.source), create=True)
        note = self.base / 'note.txt'
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                note.write_bytes(b'document')
                fs.put(str(note), 'home/nexus/Documents/nested/note.txt')
                note.write_bytes(b'unrelated')
                fs.put(str(note), 'home/nexus/private')
        finally:
            fs.close()
        self.check_documents()


if __name__ == '__main__':
    unittest.main()
