"""Exercise real qcow2 checkpoints on a tiny generated disk, without a VM or user disk."""
from pathlib import Path
import sys
import json
from unittest.mock import patch
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'arch/x86_64'))
import build
import nexus_workspace as ws


class WorkspaceTest(unittest.TestCase):
    def setUp(self):
        data = tempfile.TemporaryDirectory(prefix='nexus-test-')
        self.addCleanup(data.cleanup)
        self.root = Path(data.name)
        self.store = ws.Store(build, self.root / 'workspaces')
        self.raw = self.root / 'blank.img'
        self.boot = self.root / 'kernel.img'
        self.boot.write_bytes(b'boot fixture')
        self.raw.write_bytes(b'original' + bytes((2 << 20) - 8))
        with self.store.publish('test', self.boot) as (_, dest):
            self.store.img('convert', '-f', 'raw', '-O', 'qcow2', self.raw, dest)

    def test_restore_independent(self):
        with self.store.use('test') as (disk, kernel):
            self.store.checkpoint(disk, 'safe')
            with self.assertRaises(ValueError):
                self.store.checkpoint(disk, 'safe')
            with self.assertRaises(FileExistsError):
                self.store.restore(disk, kernel, 'safe', 'test')
            with self.assertRaises(ValueError):
                self.store.restore(disk, kernel, 'absent', 'other')
            import subprocess
            subprocess.run([self.store.tool.with_name('qemu-io' + self.store.tool.suffix), '-f', 'qcow2',
                            '-c', 'write -P 0x67 0 512', disk], check=True)
            for _ in range(5):
                self.store.checkpoint(disk)
            self.assertEqual(len(self.store.snapshots(disk)), 1 + ws.KEEP)
            self.store.restore(disk, kernel, 'safe', 'recovered')
            live = self.root / 'live.raw'
            self.store.img('convert', '-f', 'qcow2', '-O', 'raw', disk, live)
            self.assertEqual(live.read_bytes()[:512], b'g' * 512)
        with self.store.use('recovered') as (disk, boot):
            target = self.root / 'restored.raw'
            self.store.img('convert', '-f', 'qcow2', '-O', 'raw', disk, target)
            self.assertEqual(target.read_bytes(), self.raw.read_bytes())
            self.assertEqual(boot.read_bytes(), self.boot.read_bytes())
            self.assertEqual(self.store.snapshots(disk), [])

    def test_lock_wrong_kernel_and_names(self):
        for name in ('..', '.', 'nul', 'CON', 'A/B', r'C:\test', 'x,y', 'boot.img', 'x '):
            with self.assertRaises(ValueError):
                ws.label(name)
        with self.store.use('test') as (_, boot):
            with self.assertRaises(RuntimeError):
                with self.store.use('test'):
                    self.fail('lock bypass')
        boot.write_bytes(b'changed')
        with self.assertRaises(ValueError):
            with self.store.use('test'):
                self.fail('kernel mismatch')

    def test_prebuilt_checksums_and_start_resume(self):
        runtime = self.root / 'runtime'
        runtime.mkdir()
        for file in ('nexus64.img', 'desktop.elf', 'aurora_app.elf'):
            (runtime / file).write_bytes(b'Nexus Home')
        (runtime / 'sha256.json').write_text(json.dumps({p.name: ws.digest(p) for p in runtime.iterdir()}))
        (runtime / 'desktop.elf').write_bytes(b'mismatch')
        with self.assertRaisesRegex(ValueError, 'checksums'):
            self.store.create('bad', self.raw, runtime=runtime)
        with patch.object(ws, 'Store', return_value=self.store), patch.object(self.store, 'launch') as launch:
            self.assertEqual(ws.main(build, ['start', 'test', '--runtime', str(runtime)]), 0)
            launch.assert_called_once()
            self.assertFalse(launch.call_args.args[-1].network)
            self.assertEqual(launch.call_args.args[0], self.store.root / 'test' / 'desktop.qcow2')

    def test_repeated_interrupted_boot(self):
        with self.store.use('test') as (disk, boot):
            first = self.store.begin_boot(disk)
            self.store.finish_boot(disk, 0)
            for i in range(4):
                self.assertEqual(self.store.begin_boot(disk), first)
                with self.assertRaises(RuntimeError):
                    self.store.finish_boot(disk, 1)
            self.assertEqual(len(self.store.snapshots(disk)), ws.KEEP)
            self.assertIn(first, self.store.snapshots(disk))
        with patch.object(ws, 'Store', return_value=self.store):
            self.assertEqual(ws.main(build, ['recover', 'test', 'rescue']), 0)
        with self.store.use('rescue') as (disk, boot):
            self.assertIsNone(self.store.pending(disk))
        with self.store.use('test') as (disk, boot):
            self.assertEqual(self.store.begin_boot(disk), first)
            self.store.finish_boot(disk, 33)
            self.assertIsNone(self.store.pending(disk))

    def test_partial_create_never_published(self):
        with self.assertRaises(RuntimeError):
            with self.store.publish('broken', self.boot) as (_, dest):
                dest.write_bytes(b'invalid qcow2')
        self.assertFalse((self.store.root / 'broken').exists())


if __name__ == '__main__':
    unittest.main()
