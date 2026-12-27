"""Offline recovery tests using disposable desktop filesystem fixtures only."""
from contextlib import closing, redirect_stdout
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
import nexus_recovery as recovery  # noqa: E402

ext, fat, backup = recovery.ext, recovery.fat, recovery.backup


def checksum(path):
    return hashlib.sha256(path.read_bytes()).digest()


class Recovery(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.work = Path(self.temp.name)
        self.source, self.base, self.repo, self.out = (self.work / name for name in
                                                      ('current.img', 'clean.img', 'history', 'restored.img'))

    def desktop(self, path, version=b'old', files=True):
        ext.mkfs(str(path), size_bytes=16 << 20, base=0)
        with closing(ext.Writer(str(path))) as fs:
            fs.ensure_dir(['home', 'nexus'], 0o700, 1000, 1000)
            fs.put_bytes(version, '/etc/version')
            if files:
                fs.put_bytes(b'note', '/home/nexus/Documents/recipes/café.txt')
                fs.put_bytes(b'', '/home/nexus/Downloads/empty')
                fs.ensure_dir(['home', 'nexus', 'Music', 'new'])
                fs.put_bytes(b'local settings', '/home/nexus/.preferences')
                fs.put_bytes(b'other user', '/home/guest/Documents/other')

    def command(self, *args, code=0):
        proc = subprocess.run([sys.executable, '-I', '-X', 'utf8', recovery.__file__, *map(str, args), '--repo', str(self.repo)],
                              cwd=self.work, encoding='utf-8', capture_output=True)
        self.assertEqual(proc.returncode, code, proc.stdout + proc.stderr)
        self.assertNotIn('Traceback', proc.stderr)
        return proc.stdout

    def reset(self, *options, code=0):
        return self.command('reset', '--source', self.source, '--pristine', self.base, '--output', self.out,
                            *options, code=code)

    def test_pre_update_copy_and_exact_rollback(self):
        self.desktop(self.source)
        original = checksum(self.source)
        result = self.command('point', '--source', self.source, '--output', self.out)
        key, = backup.snapshots(self.repo)
        self.assertIn(key, result)
        self.assertEqual(checksum(self.out), original)
        with closing(ext.Writer(str(self.out))) as fs:
            fs.put_bytes(b'updated', '/etc/version')
        self.assertNotEqual(checksum(self.out), original)
        self.command('point', '--source', self.out)
        self.assertEqual(len(backup.snapshots(self.repo)), 2)
        recovered = self.work / 'rollback.img'
        self.command('rollback', '--snapshot', key, '--output', recovered)
        self.assertEqual(checksum(recovered), original)
        self.assertEqual(checksum(self.source), original)

    def test_reset_and_keep_personal_files(self):
        self.desktop(self.source)
        self.desktop(self.base, b'factory', files=False)
        before = checksum(self.source), checksum(self.base)
        self.reset('--keep-personal-files')
        with closing(ext.Ext4(str(self.out))) as fs:
            def read(name):
                return fs.read_file(fs.read_inode(fs.lookup(name)))
            self.assertEqual(read('/etc/version'), b'factory')
            name = '/home/nexus/Documents/recipes/café.txt'
            self.assertEqual(read(name), b'note')
            node = fs.read_inode(fs.lookup(name))
            self.assertEqual((node.uid, node.gid, node.mode & 0o7777), (1000, 1000, 0o600))
            self.assertEqual(read('/home/nexus/Downloads/empty'), b'')
            self.assertTrue(fs.lookup('/home/nexus/Music/new'))
            self.assertIsNone(fs.lookup('/home/nexus/.preferences'))
            self.assertIsNone(fs.lookup('/home/guest'))
        self.out = self.work / 'factory.img'
        self.reset()
        self.assertEqual(checksum(self.out), before[1])
        key, = backup.snapshots(self.repo)
        rollback = self.work / 'original.img'
        self.command('rollback', '--snapshot', key, '--output', rollback)
        self.assertEqual(checksum(rollback), before[0])
        self.assertEqual((checksum(self.source), checksum(self.base)), before)

    def test_fat_personal_files(self):
        for path in (self.source, self.base):
            with path.open('xb') as f:
                f.truncate(fat.LIMIT)
            with closing(fat.Fat32(str(path), create=True)) as fs, redirect_stdout(io.StringIO()):
                fs.mkdir('home/nexus')
                if path == self.source:
                    note = self.work / 'test.txt'
                    note.write_bytes(b'note')
                    fs.put(str(note), 'home/nexus/Pictures/Album/note.txt')
        self.reset('--keep-personal-files')
        rows = {}
        with self.out.open('rb') as stream:
            backup.guest_folders(self.out, stream, ['Pictures'], rows.__setitem__)
        self.assertEqual(rows['Pictures/Album/note.txt'], b'note')

    def test_existing_paths_and_aliases_are_refused(self):
        self.desktop(self.source)
        self.desktop(self.base, files=False)
        self.out.write_bytes(b'already here')
        for path in (self.out, self.source, self.base, self.repo / 'nested.img'):
            self.command('reset', '--source', self.source, '--pristine', self.base, '--output', path, code=1)
        alias = self.work / 'alias'
        os.link(self.source, alias)
        self.command('reset', '--source', self.source, '--pristine', alias, '--output', self.work / 'new.img', code=1)
        self.assertFalse(self.repo.exists())
        self.assertEqual(self.out.read_bytes(), b'already here')

    def test_source_link_or_conflict_aborts_and_keeps_point(self):
        self.desktop(self.source)
        self.desktop(self.base)
        self.reset('--keep-personal-files', code=1)
        self.assertFalse(self.out.exists())
        self.assertEqual(len(backup.snapshots(self.repo)), 1)
        self.base = self.work / 'pristine.img'
        self.desktop(self.base, files=False)
        with closing(ext.Writer(str(self.source))) as fs:
            fs.symlink('/etc/version', '/home/nexus/Documents/link')
        self.reset('--keep-personal-files', code=1)
        self.assertFalse(self.out.exists())
        self.assertEqual(len(backup.snapshots(self.repo)), 2)

    def test_invalid_base_and_corrupt_restore(self):
        self.desktop(self.source)
        self.base.write_bytes(b'wrong image')
        self.reset(code=1)
        self.assertFalse(self.out.exists())
        self.command('point', '--source', self.source)
        key, = backup.snapshots(self.repo)
        next((self.repo / 'objects').iterdir()).write_bytes(b'corrupt')
        self.command('rollback', '--snapshot', key, '--output', self.out, code=1)
        self.assertFalse(self.out.exists())

    def test_source_writer_and_dirty_image(self):
        self.desktop(self.source)
        with self.source.open('r+b') as f:
            if os.name != 'nt':
                import fcntl
                fcntl.lockf(f, fcntl.LOCK_EX)
            self.command('point', '--source', self.source, code=1)
        writer = ext.Writer(str(self.source))
        writer.f.close()  # simulate an interrupted offline edit
        self.command('point', '--source', self.source, code=1)
        self.assertFalse(self.repo.exists())

    def test_destination_appears_during_recovery(self):
        self.desktop(self.source)
        with redirect_stdout(io.StringIO()):
            key = recovery.point(self.source, self.repo)
        def concurrent_creator(_stage):
            self.out.write_bytes(b'another process')
        with patch.object(recovery, 'inspect_image', side_effect=concurrent_creator), self.assertRaises(OSError):
            recovery.rollback(self.repo, key, self.out)
        self.assertEqual(self.out.read_bytes(), b'another process')

    def test_valid_hashes_alone_do_not_make_a_restore_point(self):
        self.source.write_bytes(b'text only')
        key = backup.create(self.source, self.repo)
        self.command('rollback', '--snapshot', key, '--output', self.out, code=1)
        self.assertFalse(self.out.exists())

    def test_failed_copy_leaves_the_original_and_point_intact(self):
        self.desktop(self.source)
        self.desktop(self.base, files=False)
        original = checksum(self.source), checksum(self.base)
        with patch.object(ext.Writer, 'put_bytes', side_effect=OSError('full')), redirect_stdout(io.StringIO()):
            with self.assertRaisesRegex(OSError, 'full'):
                recovery.reset(self.source, self.base, self.repo, self.out, True)
        self.assertFalse(self.out.exists())
        self.assertEqual((checksum(self.source), checksum(self.base)), original)
        key, = backup.snapshots(self.repo)
        backup.verify(self.repo, [key])

    def test_readback_rejects_an_incorrect_file(self):
        self.desktop(self.source)
        self.desktop(self.base, files=False)
        put = ext.Writer.put_bytes

        def corrupt(writer, raw, *args, **kwargs):
            return put(writer, raw + b'!', *args, **kwargs)

        with patch.object(ext.Writer, 'put_bytes', corrupt), redirect_stdout(io.StringIO()):
            with self.assertRaisesRegex(ValueError, 'failed verification'):
                recovery.reset(self.source, self.base, self.repo, self.out, True)
        self.assertFalse(self.out.exists())


if __name__ == '__main__':
    unittest.main()
