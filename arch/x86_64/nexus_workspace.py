"""Persistent Aurora workspaces with an independent kernel and offline recovery points."""
import argparse
import contextlib
import datetime
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
from types import SimpleNamespace

HERE = Path(__file__).resolve().parent
AUTO = 'boot-'
KEEP = 3


def module(name):
    spec = importlib.util.spec_from_file_location(name, HERE / (name + '.py'))
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


def label(value):
    if not re.fullmatch('[a-zA-Z0-9][a-zA-Z0-9_-]{0,47}', value) or re.fullmatch(
            '(con|prn|aux|nul|com[0-9]|lpt[0-9])', value, re.I):
        raise ValueError('Use a short name with letters, numbers, hyphens and underscores')
    return value


def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def independent(path, directory=False):
    st = path.lstat()
    if (path.is_symlink() or getattr(st, 'st_file_attributes', 0) & 1024 or
            not (path.is_dir() if directory else path.is_file() and st.st_nlink == 1)):
        raise ValueError('Expected a private regular file or directory: ' + str(path))


@contextlib.contextmanager
def locked(folder):
    independent(folder, directory=True)
    path = folder / 'session.lock'
    independent(path)
    with path.open('r+b') as f:
        try:
            if os.name == 'nt':
                import msvcrt
                msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError as exc:
            raise RuntimeError('Workspace in use. Shut it down before continuing.') from exc
        yield


class Store:
    def __init__(self, build, root=None):
        self.build = build
        self.tool = Path(build.QEMU).with_name('qemu-img.exe' if os.name == 'nt' else 'qemu-img')
        self.root = (root or module('nexus_paths').data() / 'workspaces').resolve()
        self.root.mkdir(parents=True, exist_ok=True)
        self.preview = module('nexus_preview')

    def img(self, *argv):
        process = subprocess.run([self.tool, *argv], capture_output=True, text=True, errors='replace')
        if process.returncode:
            raise RuntimeError((process.stderr or process.stdout or 'Disk operation failed').strip()[-800:])
        return process.stdout

    @contextlib.contextmanager
    def publish(self, name, kernel):
        target = self.root / label(name)
        if os.path.lexists(target):
            raise FileExistsError('Choose a new workspace name. Existing workspace preserved.')
        with tempfile.TemporaryDirectory(prefix='.building-', dir=self.root) as temp:
            work = Path(temp)
            final = work / 'ready'
            final.mkdir(mode=0o700)
            dest = final / 'desktop.qcow2'
            boot = final / 'kernel.img'
            shutil.copyfile(kernel, boot)
            yield work, dest
            self.img('check', '-q', '-f', 'qcow2', dest)
            info = self.inspect(dest)
            record = dict(version=1, created=datetime.datetime.now(datetime.timezone.utc).isoformat(),
                          kernel=digest(boot), capacity=info['virtual-size'])
            (final / 'profile.json').write_text(json.dumps(record, indent=2) + '\n')
            (final / 'session.lock').write_bytes(b'0')
            final.rename(target)
        print('Created', name, 'in', target)

    def create(self, name, disk, rar=False, runtime=None, rootfs=None, cloud=False, size_gib=None, voice=False):
        disk = disk.resolve(strict=True)
        source = self.build.OUT if runtime is None else runtime.resolve(strict=True)
        artifacts = [source / file for file in ('nexus64.img', 'desktop.elf', 'aurora_app.elf')]
        before_build = [digest(path) for path in artifacts]
        if b'Nexus Home' not in artifacts[2].read_bytes():
            raise ValueError('Aurora is out of date. Use --build with the current kernel.')
        if runtime is not None:
            manifest = json.loads((source / 'sha256.json').read_text(encoding='utf-8'))
            if manifest != dict(zip([path.name for path in artifacts], before_build)):
                raise ValueError('Runtime files do not match the supplied checksums')
        with self.publish(name, artifacts[0]) as (work, dest):
            extra = module('rar_runtime').files() if rar else {}
            extra.update(self.preview.tool_files(rootfs, cloud, voice))
            overlay = work / 'aurora.qcow2'
            before = disk.stat()
            base = disk
            if size_gib and before.st_size < size_gib << 30:
                if not 1 <= size_gib <= 128:
                    raise ValueError('Workspace capacity must be between 1 and 128 GiB')
                print('Growing the independent FAT32 copy to', size_gib, 'GiB', flush=True)
                module('aurora').require_idle([disk])
                installer = module('apps_install')
                base = work / 'expanded.img'
                try:
                    installer.grow(disk, base, size_gib * 1024)
                except installer.InstallError as exc:
                    raise ValueError('Unable to grow this source. Try without --size-gib. ' + str(exc)) from exc
            self.preview.stage(SimpleNamespace(OUT=source), base, overlay, app='home', extra=extra)
            if before_build != [digest(path) for path in artifacts]:
                raise RuntimeError('Runtime changed during staging. Stop any concurrent build.')
            print('Copying the desktop to a private disk. Keep the source VM closed.', flush=True)
            self.img('convert', '-f', 'qcow2', '-O', 'qcow2', overlay, dest)
            after = disk.stat()
            if (before.st_size, before.st_mtime_ns, before.st_ino) != (after.st_size, after.st_mtime_ns, after.st_ino):
                raise RuntimeError('Source changed during copy. The new workspace was discarded.')

    def inspect(self, disk):
        info = json.loads(self.img('info', '-f', 'qcow2', '--output=json', disk))
        if info.get('backing-filename') or info.get('format-specific', {}).get('data', {}).get('data-file'):
            raise ValueError('Workspace must be self-contained')
        if info.get('format') != 'qcow2' or info.get('virtual-size', 0) <= 0:
            raise ValueError('Invalid disk metadata')
        return info

    @contextlib.contextmanager
    def use(self, name):
        folder = self.root / label(name)
        with locked(folder):
            disk, boot, meta = (folder / f for f in ('desktop.qcow2', 'kernel.img', 'profile.json'))
            for f in (disk, boot, meta):
                independent(f)
            record = json.loads(meta.read_text())
            if not isinstance(record, dict) or record.get('version') != 1 or record.get('kernel') != digest(boot):
                raise ValueError('Workspace metadata or kernel has changed. No VM started.')
            if self.inspect(disk)['virtual-size'] != record.get('capacity'):
                raise ValueError('Unexpected workspace disk size')
            yield disk, boot

    def snapshots(self, disk):
        return [item['name'] for item in self.inspect(disk).get('snapshots', [])]

    def pending(self, disk):
        marker = disk.with_name('pending-boot')
        if not os.path.lexists(marker):
            return None
        independent(marker)
        title = marker.read_text(encoding='ascii')
        if not re.fullmatch(r'boot-\d{19}', title) or title not in self.snapshots(disk):
            raise ValueError('Recovery marker is invalid. Check the disk and restore a named checkpoint.')
        return title

    def begin_boot(self, disk):
        previous = self.pending(disk)
        if previous:
            print('Previous shutdown was not confirmed. Checking the disk and retaining', previous)
            self.img('check', '-q', '-f', 'qcow2', disk)
        title = self.checkpoint(disk, protect=previous)
        if not previous:
            with tempfile.NamedTemporaryFile(dir=disk.parent, delete=False) as f:
                f.write(title.encode('ascii'))
                f.flush()
                os.fsync(f.fileno())
            Path(f.name).replace(disk.with_name('pending-boot'))
        return previous or title

    def finish_boot(self, disk, result):
        if result == 33:
            disk.with_name('pending-boot').unlink()
            return
        print('Guest shutdown was not confirmed. Files have not been rolled back.')
        print('Restore a separate copy with: build.bat workspace recover', disk.parent.name, 'recovered')
        if result:
            raise RuntimeError(f'QEMU returned {result}. The pre-boot checkpoint is available for recovery.')

    def checkpoint(self, disk, title=None, protect=None):
        previous = self.snapshots(disk)
        automatic = title is None
        if automatic:
            title = AUTO + str(time.time_ns())
        elif label(title).lower().startswith(AUTO) or title.isdigit():
            raise ValueError('Choose a checkpoint name with a letter and without the boot- prefix')
        if title in previous:
            raise ValueError('A checkpoint already has that name')
        self.img('snapshot', '-c', title, disk)
        if title not in self.snapshots(disk):
            raise RuntimeError('Could not verify checkpoint')
        print('Checkpoint', title, flush=True)
        if automatic:
            old = sorted(s for s in previous if re.fullmatch(r'boot-\d{19}', s))
            candidates = [s for s in old if s != protect]
            for item in candidates[:max(0, len(old) + 1 - KEEP)]:
                self.img('snapshot', '-d', item, disk)
        return title

    def restore(self, disk, kernel, title, new_name):
        if label(title) not in self.snapshots(disk):
            raise ValueError('Unknown checkpoint. Use status to list available checkpoints.')
        with self.publish(new_name, kernel) as (_, dest):
            self.img('convert', '-l', 'snapshot.name=' + title, '-f', 'qcow2', '-O', 'qcow2', disk, dest)

    def launch(self, disk, kernel, args):
        build = self.build
        venus = args.graphics == 'venus'
        qemu, env = build.venus_qemu() if venus else (build.QEMU, os.environ.copy())
        env.pop('QEMU_SDL_HIDDEN', None)
        options = build.desktop_machine_options(str(disk).replace(',', ',,'), gpu=args.graphics == 'virgl',
                                                vulkan=venus, network=args.network, root_format='qcow2',
                                                boot_image=kernel)
        if args.games:
            games = module('games_disk').launcher_options()
            if not games:
                raise ValueError('Cannot attach the requested games disk')
            print('The shared games disk is writable and separate from workspace checkpoints.')
            options.extend(games)
        cmd = [qemu, *build.desktop_cpu_options(vulkan=venus), '-smp', str(args.cpus or build.desktop_cpu_count()),
               '-m', str(build.desktop_memory_mb(args.memory)), *options, *build.desktop_audio_options(),
               '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', '-serial', 'null', '-no-reboot',
               '-name', 'NexusOS - ' + disk.parent.name]
        self.begin_boot(disk)
        with subprocess.Popen(cmd) as proc:
            build.unthrottle(proc.pid)
            rc = proc.wait()
        self.finish_boot(disk, rc)


def main(build, argv):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='action', required=True)
    commands.add_parser('list')
    for action in ['create', 'start', 'run', 'status', 'check', 'checkpoint', 'restore', 'recover']:
        sub = commands.add_parser(action)
        sub.add_argument('name')
        if action in ('create', 'start'):
            module('nexus_preview').add_tools(sub)
            sub.add_argument('--size-gib', type=int, help='minimum virtual disk size for a new workspace (1-128 GiB)')
            sub.add_argument('--disk', type=Path, default=build.OUT / 'desktop64.img')
            inputs = sub.add_mutually_exclusive_group()
            inputs.add_argument('--runtime', type=Path, help='use a prebuilt kernel and Aurora with sha256.json')
            inputs.add_argument('--build', action='store_true', help='rebuild Aurora before copying')
            sub.add_argument('--rar', action='store_true', help='include RAR extraction')
        if action in ('run', 'start'):
            sub.add_argument('--memory', type=int, default=0, help='guest RAM in MiB (1024-16384)')
            sub.add_argument('--cpus', type=int, choices=range(1, 5))
            sub.add_argument('--games', action='store_true', help='attach the shared writable games disk')
            sub.add_argument('--network', action='store_true')
            sub.add_argument('--graphics', choices=('cpu', 'virgl', 'venus'), default='cpu')
        if action in ('checkpoint', 'restore'):
            sub.add_argument('checkpoint')
        if action in ('restore', 'recover'):
            sub.add_argument('destination', help='a new workspace, leaving the original intact')
    args = parser.parse_args(argv)
    if getattr(args, 'size_gib', None) is not None and not 1 <= args.size_gib <= 128:
        parser.error('Expected 1 to 128 GiB')
    if getattr(args, 'memory', 0) and not 1024 <= args.memory <= 16384:
        parser.error('Expected 1024 to 16384 MiB')
    try:
        store = Store(build)
        if args.action == 'list':
            for folder in sorted(store.root.iterdir()):
                if not folder.name.startswith('.') and (folder / 'profile.json').is_file():
                    print(folder.name)
        else:
            if args.action == 'create' or (args.action == 'start' and not os.path.lexists(store.root / label(args.name))):
                if args.build:
                    module('aurora').build()
                store.create(args.name, args.disk, args.rar, args.runtime, args.rootfs, args.cloud, args.size_gib, args.voice)
                if args.action == 'create':
                    return 0
            with store.use(args.name) as (disk, kernel):
                if args.action in ('run', 'start'):
                    store.launch(disk, kernel, args)
                elif args.action == 'checkpoint':
                    store.checkpoint(disk, args.checkpoint)
                elif args.action == 'recover':
                    title = store.pending(disk)
                    if not title:
                        raise ValueError('No interrupted boot. Use status and restore to select a checkpoint.')
                    store.restore(disk, kernel, title, args.destination)
                elif args.action == 'restore':
                    store.restore(disk, kernel, args.checkpoint, args.destination)
                else:
                    if args.action == 'check':
                        store.img('check', '-q', '-f', 'qcow2', disk)
                        print('Disk and kernel checks passed')
                    pending = store.pending(disk)
                    if pending:
                        print('Interrupted boot. Protected recovery point:', pending)
                    print('Location:', disk.parent)
                    print('Virtual capacity: %.2f GiB' % (store.inspect(disk)['virtual-size'] / (1 << 30)))
                    print('Disk file: %.2f GiB' % (disk.stat().st_size / (1 << 30)))
                    print('Checkpoints:', ', '.join(store.snapshots(disk)) or 'none')
    except (OSError, RuntimeError, ValueError) as exc:
        parser.error(str(exc))
    return 0
