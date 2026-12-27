"""Offline Nexus Fork transactions, real qcow2 disks from a blank FAT fixture."""
import hashlib
import json
import shutil
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import nexus_fork as fork
import nexus_fork_package as pack


class ForkTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='fork tests, ')
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        lab = self.folder / 'runtime'
        lab.mkdir()
        base = lab / 'base.img'
        with base.open('xb') as f:
            f.truncate(16 << 20)
        with fork.filesystem(base, write=True, create=True):
            pass
        (lab / 'kernel.img').write_bytes(b'kernel')
        (lab / 'runtime.json').write_text(json.dumps({k: fork.ws.digest(lab / k) for k in ('kernel.img', 'base.img')}))
        self.store = fork.Store(self.folder / 'Library', lab)
        self.store.demo('Lab')
        self.share = self.folder / 'shared.nxfork'

    @unittest.skipUnless(sys.platform == 'win32', 'Windows short path aliases')
    def test_short_library_path_keeps_the_relative_backing_name(self):
        import ctypes
        alias = ctypes.create_unicode_buffer(32768)
        length = ctypes.windll.kernel32.GetShortPathNameW(str(self.folder), alias, len(alias))
        self.assertTrue(0 < length < len(alias))
        folder = Path(alias.value)
        if folder == self.folder.resolve():
            self.skipTest('No short path alias on this volume')
        self.assertTrue(folder.samefile(self.folder))
        library = fork.Store(folder / 'Library', self.store.runtime)
        library.demo('Alias')
        with library.use('Alias') as (disk, _, info):
            self.assertEqual(library.images.inspect(disk)['backing-filename'], fork.backing(info['base']))

    def test_clone_and_rollback_keep_edits_private(self):
        self.store.checkpoint('Lab', 'Intro')
        self.store.clone('Lab', 'Student', 'Intro')
        with self.store.use('Lab') as (disk, boot, info):
            raw = self.folder / 'lab.raw'
            self.store.images.img('convert', '-f', 'qcow2', '-O', 'raw', disk, raw)
            with fork.filesystem(raw, write=True) as fs:
                edited = self.folder / 'host.txt'
                edited.write_bytes(b'edit\n')
                fs.put(edited, 'home/nexus/Project/hello.py')
                fs.put(edited, 'home/nexus/Project/extra.txt')
            # Simulate guest writes while retaining the checkpoint.
            changed = self.folder / 'changes.qcow2'
            self.store.images.img('convert', '-f', 'raw', '-O', 'qcow2', raw, changed)
            self.store.images.img('rebase', '-u', '-f', 'qcow2', '-b', disk, '-F', 'qcow2', changed)
            self.store.images.img('commit', '-f', 'qcow2', changed)
        self.store.clone('Lab', 'Current')
        def value(key):
            return pack.unpack(self.store.preview(key, ['hello.py'], ''))[2]['hello.py']
        self.assertEqual(value('Lab'), b'edit\n')
        self.assertEqual(value('Current'), b'edit\n')
        self.assertNotEqual(value('Student'), b'edit\n')
        with self.assertRaises(ValueError):
            self.store.preview('Lab', ['extra.txt'], '')
        before = self.store.rollback('Lab', 'Intro')
        self.assertEqual(value('Student'), value('Lab'))
        self.store.rollback('Lab', before)
        self.assertEqual(value('Lab'), b'edit\n')
        self.assertLess((self.store.root / 'Current/desktop.qcow2').stat().st_size, 2 << 20)

    def test_reviewed_selection_only(self):
        blob = self.store.preview('Lab', ['hello.py'], '00:15')
        sha = hashlib.sha256(blob).hexdigest()
        with self.assertRaises(ValueError):
            self.store.export('Lab', self.share, ['hello.sh'], '00:15', expected_sha256=sha)
        self.assertFalse(self.share.exists())
        self.assertEqual(self.store.export('Lab', self.share, ['hello.py'], '00:15', expected_sha256=sha), sha)
        self.assertEqual(self.store.inspect(self.share)['files'], ['hello.py'])
        self.assertNotIn(b'README.md', self.share.read_bytes())
        self.assertNotIn(b'kernel', self.share.read_bytes())
        link = self.store.link(self.share)
        with self.assertRaises(ValueError):
            self.store.import_package('Other', link, expected_sha256='0' * 64)
        self.store.import_package('Other', link, expected_sha256=sha)
        self.assertEqual(self.store.preview('Other', ['hello.py'], '00:15'), blob)
        self.assertEqual(len(self.store.list()), 2)
        with self.assertRaises(FileExistsError):
            self.store.import_package('Other', self.share)
        with self.assertRaises(ValueError):
            self.store.preview('Lab', ['../hello.py'], '')

    def test_course_checks_digest_order_and_names(self):
        first = self.folder / 'first.nxfork'
        page = self.folder / 'course.html'
        pack.write(first, pack.pack('Lesson', '00:00', {'lab.py': b'print(1)'}))
        pack.write(self.share, pack.pack('Lesson', '12:40', {'lab.py': b'print(2)'}))
        with self.assertRaises(ValueError):
            self.store.course_preview([first, first])
        records = self.store.course_preview([self.share, first])
        self.assertEqual([r['chapter'] for r in records], ['00:00', '12:40'])
        self.store.course(records, page)
        self.assertIn('12:40', page.read_text(encoding='utf8'))
        with self.assertRaises(FileExistsError):
            self.store.course(records, page)
        self.share.write_bytes(pack.pack('Lesson', '12:40', {'lab.py': b'print(3)'}))
        with self.assertRaises(ValueError):
            self.store.course(records, self.folder / 'changed.html')
        self.assertFalse((self.folder / 'changed.html').exists())
        self.share.write_bytes(pack.pack('Another', '12:40', {'lab.py': b'print(3)'}))
        with self.assertRaises(ValueError):
            self.store.course_preview([first, self.share])

    def test_guest_symlink_is_never_shared(self):
        raw = self.folder / 'links.raw'
        shutil.copyfile(self.store.runtime / 'base.img', raw)
        with fork.filesystem(raw, write=True) as fs:
            fork.stage(fs, [*fork.PROJECT, 'readme.txt'], b'other.txt')
            directory = fs.lookup_dir(fork.PROJECT)
            cluster, offset, old = fs.find_name(directory, 'readme.txt')
            record = bytearray(old)
            record[12] = 0xa2
            fs.put_entry(cluster, offset, record)
            with self.assertRaises(ValueError):
                fork.project_files(fs, ['readme.txt'])

    def test_interrupted_start_lock_and_recovery(self):
        with self.store.use('Lab') as (disk, boot, info):
            with self.assertRaises(RuntimeError):
                self.store.clone('Lab', 'Duplicate')
            self.assertTrue(self.store.list()[0]['running'])
            prior = self.store.images.begin_boot(disk)
        self.assertTrue(self.store.list()[0]['pending'])
        self.store.rollback('Lab', prior)
        self.assertFalse(self.store.list()[0]['pending'])
        with self.store.use('Lab') as (disk, boot, info):
            boot.write_bytes(b'changed')
        with self.assertRaises(ValueError):
            self.store.clone('Lab', 'Copy')

    def test_atomic_rejection_and_integrity(self):
        with self.assertRaises(ValueError):
            self.store.clone('Lab', '../name')
        with self.assertRaises(ValueError):
            self.store.clone('Lab', 'Temp', 'Missing')
        self.store.checkpoint('Lab', 'first')
        with self.assertRaises(ValueError):
            self.store.checkpoint('Lab', 'first')
        with patch.object(self.store.images, 'img', side_effect=RuntimeError('failed conversion')):
            with self.assertRaises(RuntimeError):
                self.store.demo('Partial')
        self.assertEqual([item['name'] for item in self.store.list()], ['Lab'])
        baseline, = (self.store.root / '.runtime').glob('*.img')
        with baseline.open('r+b') as f:
            f.write(b'*')
        with self.assertRaises(ValueError):
            self.store.preview('Lab', ['hello.sh'], '')


if __name__ == '__main__':
    unittest.main()
