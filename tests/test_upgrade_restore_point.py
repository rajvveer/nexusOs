"""Host-only System Upgrade tests with a generated, partitioned FAT32 desktop."""
from contextlib import closing, redirect_stdout, redirect_stderr
import hashlib
import io
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'arch' / 'x86_64'))
import migrate_disk as upgrade  # noqa: E402
import nexus_recovery as recovery  # noqa: E402

fat, backup = recovery.fat, recovery.backup


def checksum(path):
    return hashlib.sha256(path.read_bytes()).digest()


class UpgradePoint(unittest.TestCase):
    def setUp(self):
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.work = Path(td.name)
        self.disk = self.work / 'test.img'
        self.repo = self.work / 'history'
        volume, request = self.work / 'volume', self.work / 'request'
        request.write_bytes(b'{"version":1,"user":"nexus","password_hash":"$6$fixtureonly"}')
        with volume.open('xb') as f:
            f.truncate(fat.LIMIT)
        with closing(fat.Fat32(str(volume), create=True)) as fs, redirect_stdout(io.StringIO()):
            fs.put(str(request), upgrade.REQUEST)
            request.write_bytes(b'personal data fixture')
            fs.put(str(request), 'home/nexus/Documents/test.txt')
        sector = bytearray(512)
        sector[510:] = b'\x55\xaa'
        sector[446 + 4] = 0x0C
        struct.pack_into('<II', sector, 446 + 8, fat.DATA_LBA, fat.LIMIT // 512)
        with self.disk.open('xb') as f:
            f.write(sector)
            f.seek(fat.DATA_LBA * 512)
            f.write(volume.read_bytes())
        self.original = checksum(self.disk)
        self.assertEqual(upgrade.pending(self.disk), 'upgrade')
        env = patch.dict(os.environ, NEXUS_RESTORE_REPO=str(self.repo), NEXUS_UPGRADE_FREE_BYTES=str(4 << 30))
        env.start()
        self.addCleanup(env.stop)

        # Exercise the actual launcher, backup, FAT conversion and disk switching.
        # Omit Debian package downloads and service installation.
        load = upgrade.module
        self.started = False

        def module(name, path):
            if name == 'migrate_sysinstall':
                return SimpleNamespace(new_system=self.convert)
            return load(name, path)

        modules = patch.object(upgrade, 'module', module)
        modules.start()
        self.addCleanup(modules.stop)

    def convert(self, target, source, *args, **kwargs):
        self.started = True
        if 'NEXUS_RESTORE_REPO' in os.environ:
            key, = backup.snapshots(self.repo)
            backup.verify(self.repo, [key])
        stats = upgrade.f2e.convert(str(source), str(target), size_mib=48, skips=(), case_sources=(), case_lists=())
        return {'converted': stats}

    def assert_unchanged(self):
        self.assertFalse(self.started)
        self.assertEqual(checksum(self.disk), self.original)
        self.assertEqual(upgrade.pending(self.disk), 'upgrade')
        for suffix in ('.upgrade.lock', '.upgrade.json', '-fat.img'):
            self.assertFalse(upgrade.side(self.disk, suffix).exists())

    def test_automatic_point_survives_finish_and_restores_without_repeating_upgrade(self):
        log = io.StringIO()
        with redirect_stdout(log):
            self.assertTrue(upgrade.launcher_step(self.disk), log.getvalue())
            self.assertTrue(self.started)
            self.assertEqual(upgrade.kind_of(self.disk), 'ext4')
            key, = backup.snapshots(self.repo)
            self.assertEqual(upgrade.state_of(self.disk)['restore_point'], key)
            self.assertEqual(checksum(upgrade.side(self.disk, '-fat.img')), self.original)
            upgrade.finish(self.disk, yes=True)
        self.assertFalse(upgrade.side(self.disk, '-fat.img').exists())
        for cancel in (True, False):
            output = self.work / ('safe.img' if cancel else 'exact.img')
            args = [sys.executable, '-I', '-X', 'utf8', recovery.__file__, 'rollback', '--repo', str(self.repo),
                    '--snapshot', key, '--output', str(output)]
            if cancel:
                args.append('--cancel-upgrade')
            proc = subprocess.run(args, encoding='utf-8', capture_output=True, cwd=self.work)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertEqual(upgrade.pending(output), None if cancel else 'upgrade')
            self.assertEqual(upgrade.fat_read(output, '/home/nexus/Documents/test.txt'), b'personal data fixture')
            if not cancel:
                self.assertEqual(checksum(output), self.original)

    def test_no_opt_in_keeps_only_normal_sibling(self):
        del os.environ['NEXUS_RESTORE_REPO']
        log = io.StringIO()
        with redirect_stdout(log):
            self.assertTrue(upgrade.launcher_step(self.disk), log.getvalue())
        self.assertTrue(self.started)
        self.assertNotIn('restore_point', upgrade.state_of(self.disk))
        self.assertEqual(checksum(upgrade.side(self.disk, '-fat.img')), self.original)
        self.assertFalse(self.repo.exists())

    def test_cancel_requires_a_pending_request(self):
        with closing(fat.Fat32(str(self.disk))) as fs, redirect_stdout(io.StringIO()):
            fs.rm(upgrade.REQUEST)
        key = backup.create(self.disk, self.repo)
        output = self.work / 'unexpected.img'
        with self.assertRaisesRegex(ValueError, 'no pending'):
            recovery.rollback(self.repo, key, output, cancel_upgrade=True)
        self.assertFalse(output.exists())

    def test_verification_failure_precedes_staging_and_preserves_request(self):
        stage = upgrade.side(self.disk, '.upgrading')
        stage.write_bytes(b'previous attempt')
        log = io.StringIO()
        with patch.object(backup, 'verify', side_effect=ValueError('verification failure')), redirect_stdout(log):
            self.assertFalse(upgrade.launcher_step(self.disk))
        self.assertIn('verification failure', log.getvalue())
        self.assertEqual(stage.read_bytes(), b'previous attempt')
        self.assert_unchanged()

    def test_space_is_rechecked_after_backup(self):
        with patch.object(upgrade, 'free_bytes', side_effect=[4 << 30, 0]), redirect_stdout(io.StringIO()):
            self.assertFalse(upgrade.launcher_step(self.disk))
        self.assertEqual(len(backup.snapshots(self.repo)), 1)
        self.assert_unchanged()

    def test_refuse_conflicting_options_or_paths(self):
        for repo, extra in (('', []), (str(self.disk), []), (str(upgrade.side(self.disk, '-fat.img')), []),
                            (str(self.repo), ['--skip', '/unused'])):
            with self.subTest(repo=repo), redirect_stderr(io.StringIO()):
                os.environ['NEXUS_RESTORE_REPO'] = repo
                self.assertEqual(upgrade.main(['run', '--yes', '--disk', str(self.disk), *extra]), 2)
                self.assert_unchanged()
                self.assertFalse(self.repo.exists())


if __name__ == '__main__':
    unittest.main()
