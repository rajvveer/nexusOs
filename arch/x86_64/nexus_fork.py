"""Nexus Fork. Local desktop copies and portable, reviewed text lessons."""
import argparse
import contextlib
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parents[1] / 'userland'), str(HERE.parents[1] / 'tests')]
import build
import fatput
import overlay_stage
import nexus_workspace as ws
import nexus_fork_package as package
from nexus_ghost import local_bridge


PROJECT = ['home', 'nexus', 'Project']
DEMO = {
    'README.md': b"""Hello, NexusOS

1. Open hello.py in Notes. Change the word "Nexus" and press Ctrl+S.
2. Return to Nexus Fork and open Terminal.
3. Type python3 hello.py and press Enter. Try sh hello.sh too.

Use the desktop's Shut Down action before switching back to Windows.
Save a checkpoint in Nexus Fork, then fork a second copy or share
only the files you choose. Read any shared code before running it.
""",
    'hello.py': b"""name = "Nexus"
for step in range(1, 4):
    print("  " * step + f"Hello, {name}!  {step}/3")
""",
    'hello.sh': b'#!/bin/sh\necho "Hello from a private NexusOS desktop!"\n',
}


@contextlib.contextmanager
def filesystem(path, *, write=False, create=False):
    try:
        fs = fatput.Fat32(path, readonly=not write, create=create)
        try:
            yield fs
        finally:
            fs.close()
    except SystemExit as exc:
        raise ValueError(str(exc)) from exc


def stage(fs, path, data):
    parent = fs.lookup_dir(path[:-1], create=True)
    if fs.find_name(parent, path[-1]):
        raise ValueError('Unexpected file in the clean template: ' + path[-1])
    first = fs.alloc((len(data) + fs.cl_bytes - 1) // fs.cl_bytes)
    for i, block in enumerate(fs.chain(first) if data else ()):
        fs.wr(fs.cl_off(block), data[i * fs.cl_bytes:(i + 1) * fs.cl_bytes])
    fs.create_entry(parent, path[-1], 0x20, first, len(data))
    fs.flush_fat()


def project_files(fs, selected):
    # Never follow filesystem links, resolve a short alias or enumerate the home tree.
    directory = fs.lookup_dir(PROJECT)
    files = {}
    for leaf, _, _, entry, _ in fs.named_entries(directory):
        if leaf not in selected:
            continue
        if leaf in files or entry[11] & 0x1e or entry[12] & 0xe0 == 0xa0:
            raise ValueError('Expected a regular project file: ' + leaf)
        size = int.from_bytes(entry[28:32], 'little')
        if size > package.MAX_FILE:
            raise ValueError(leaf + ' exceeds the file size limit.')
        first = int.from_bytes(entry[20:22], 'little') << 16 | int.from_bytes(entry[26:28], 'little')
        chunks = fs.chain(first) if size else []
        if len(chunks) != (size + fs.cl_bytes - 1) // fs.cl_bytes:
            raise ValueError('Invalid guest file size: ' + leaf)
        files[leaf] = fs.read_chain(first, size)
    if set(files) != set(selected):
        raise ValueError('Missing or renamed project file. Check the Project folder.')
    return files


def reviewed(blob, expected):
    digest = hashlib.sha256(blob).hexdigest()
    if expected is not None and digest != expected:
        raise ValueError('The project changed after review. Preview it again.')
    return digest


def metadata(file):
    ws.independent(file)
    if file.stat().st_size > 8192:
        raise ValueError('Unexpected metadata size.')
    record = json.loads(file.read_text(encoding='utf8'))
    if not isinstance(record, dict):
        raise ValueError('Invalid metadata.')
    return record


def write_page(destination, html):
    target = package._local(destination)
    if target.suffix.lower() != '.html':
        raise ValueError('Save the lesson page as an .html file.')
    package.publish(target, html.encode('utf8'))


def check_hash(value):
    if not isinstance(value, str) or not re.fullmatch('[a-f0-9]{64}', value):
        raise ValueError('Invalid checksum.')
    return value


class Images(ws.Store):
    """Keep workspace locking and checkpoint retention, with one pinned raw backing file."""
    def __init__(self):
        self.tool = Path(build.QEMU).with_name('qemu-img.exe' if os.name == 'nt' else 'qemu-img')

    def img(self, *args):
        if not self.tool.is_file():
            raise RuntimeError('Install QEMU for Windows in C:\\Program Files\\qemu first.')
        p = subprocess.run([self.tool, *args], capture_output=True, text=True, errors='replace',
                           creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
        if p.returncode:
            raise RuntimeError((p.stderr or p.stdout or 'Disk operation failed').strip()[-600:])
        return p.stdout

    def inspect(self, disk):
        return json.loads(self.img('info', '-f', 'qcow2', '--output=json', disk))

    def validate(self, disk, digest, size):
        # Refuse other backing stores and external data files before opening the chain.
        ws.independent(disk)
        with disk.open('rb') as f:
            header = f.read(104)
            if len(header) < 104 or header[:8] != b'QFI\xfb\x00\x00\x00\x03':
                raise ValueError('Unexpected disk format.')
            offset, length = struct.unpack_from('>QI', header, 8)
            expected = backing(digest).encode()
            if not 104 <= offset < 65536 or length != len(expected) or header[79] & 4:
                raise ValueError('Unexpected disk backing data.')
            f.seek(offset)
            if f.read(length) != expected:
                raise ValueError('Incorrect desktop backing image.')
        info = self.inspect(disk)
        if (info.get('virtual-size') != size or info.get('backing-filename-format') != 'raw'
                or info.get('backing-filename') != backing(digest)):
            raise ValueError('Incorrect desktop image metadata.')


def backing(digest):
    return '../.runtime/' + check_hash(digest) + '.img'


class Store:
    def __init__(self, root=None, runtime=None):
        default = Path(os.environ.get('LOCALAPPDATA') or Path.home()) / 'NexusFork' / 'Library'
        self.root = Path(root or default).absolute()
        self.runtime = Path(runtime or HERE / 'out' / 'fork-runtime').absolute()
        self.root.mkdir(parents=True, exist_ok=True, mode=0o700)
        ws.independent(self.root, directory=True)
        self.cache = self.root / '.runtime'
        self.cache.mkdir(mode=0o700, exist_ok=True)
        ws.independent(self.cache, directory=True)
        self.images = Images()
        self.ghost_model = True  # Local only. The launcher may opt into API or switch off.

    def _base(self, digest, source=None):
        path = self.cache / (check_hash(digest) + '.img')
        if source is not None and not os.path.lexists(path):
            with tempfile.TemporaryDirectory(dir=self.cache) as temp:
                copy = Path(temp) / 'clean.img'
                ws.independent(source)
                shutil.copyfile(source, copy)
                if ws.digest(copy) != digest:
                    raise ValueError('Runtime image checksum mismatch.')
                try:
                    copy.rename(path)
                except FileExistsError:
                    pass   # another creator published the same verified image
        ws.independent(path)
        if ws.digest(path) != digest:
            raise ValueError('The local desktop template has changed. Restore it from your kit.')
        return path

    def _profile(self, folder):
        ws.independent(folder, directory=True)
        info = metadata(folder / 'fork.json')
        if info.get('runtime') != package.RUNTIME or not isinstance(info.get('files'), list):
            raise ValueError('Unknown lab format.')
        check_hash(info.get('base'))
        check_hash(info.get('kernel'))
        files = info['files']
        if not 1 <= len(files) <= package.MAX_FILES:
            raise ValueError('Bad project file count.')
        for file in files:
            package.validate_name(file)
        if len(set(f.lower() for f in files)) != len(files):
            raise ValueError('Duplicate project name.')
        package.validate_title(info.get('title'), info.get('chapter'))
        return info

    @contextlib.contextmanager
    def use(self, name):
        folder = self.root / ws.label(name)
        with ws.locked(folder):
            info = self._profile(folder)
            disk, boot = folder / 'desktop.qcow2', folder / 'kernel.img'
            ws.independent(boot)
            if ws.digest(boot) != info['kernel']:
                raise ValueError('Kernel checksum mismatch.')
            base = self._base(info['base'])
            self.images.validate(disk, info['base'], base.stat().st_size)
            yield disk, boot, info

    @contextlib.contextmanager
    def _publish(self, name, boot, info):
        target = self.root / ws.label(name)
        if os.path.lexists(target):
            raise FileExistsError('That desktop already exists. Pick a new name.')
        with tempfile.TemporaryDirectory(prefix='.creating-', dir=self.root) as stage_dir:
            # The final folder and this temporary one have the same relative path to .runtime.
            folder = Path(stage_dir)
            dest = folder / 'desktop.qcow2'
            ws.independent(boot)
            shutil.copyfile(boot, folder / 'kernel.img')
            if ws.digest(folder / 'kernel.img') != info['kernel']:
                raise ValueError('Kernel checksum mismatch.')
            yield dest
            self.images.validate(dest, info['base'], (self.cache / (info['base'] + '.img')).stat().st_size)
            self.images.img('check', '-q', '-f', 'qcow2', dest)
            (folder / 'fork.json').write_text(json.dumps(info) + '\n', encoding='utf8')
            (folder / 'session.lock').write_bytes(b'0')
            folder.rename(target)

    def _seed(self, name, blob):
        title, chapter, files = package.unpack(blob)
        if not (self.runtime / 'runtime.json').is_file():
            raise ValueError('Missing Aurora lab. Extract the entire Windows kit or build the Fork runtime.')
        manifest = metadata(self.runtime / 'runtime.json')
        digest = check_hash(manifest.get('base.img'))
        base = self._base(digest, self.runtime / 'base.img')
        info = dict(base=digest, kernel=check_hash(manifest.get('kernel.img')), runtime=package.RUNTIME,
                    title=title, chapter=chapter, files=list(files), ghost=manifest.get("ghost") == 1,
                    live_apps=manifest.get("live_apps") == 1, chrome=manifest.get("chrome") == 1)
        with self._publish(name, self.runtime / 'kernel.img', info) as dest:
            with overlay_stage.edit_overlay(base, dest) as fs:
                stage(fs, ['nexus', 'desktop.args'], b'--aurora\n/bin/aurora-app\nfork\n')
                stage(fs, ['nexus', 'fork.txt'], ('\n'.join([title, chapter, *files]) + '\n').encode())
                stage(fs, ['usr', 'share', 'applications', 'nexus-fork.desktop'],
                      b'[Desktop Entry]\nType=Application\nName=Nexus Fork\nExec=/bin/aurora-app fork\nTerminal=false\n')
                for leaf, data in files.items():
                    stage(fs, [*PROJECT, leaf], data)
                if project_files(fs, list(files)) != files:
                    raise ValueError('Could not verify the staged project.')

    def demo(self, name):
        self._seed(name, package.pack('Hello, NexusOS', '12:40', DEMO))

    def create(self, name, title, chapter, paths):
        self._seed(name, package.pack(title, chapter, package.collect(paths)))

    def inspect(self, source):
        blob = package.read(source)
        title, chapter, files = package.unpack(blob)
        return dict(title=title, chapter=chapter, files=list(files), sha256=reviewed(blob, None))

    def import_package(self, name, source, *, expected_sha256=None):
        blob = package.read(source)
        reviewed(blob, expected_sha256)
        self._seed(name, blob)

    def link(self, path):
        return package.link(package.read(path))

    def preview(self, name, files, chapter):
        with self.use(name) as (disk, _, info):
            if not files or any(f not in info['files'] for f in files) or len(set(files)) != len(files):
                raise ValueError('Select files from the original project list.')
            with tempfile.TemporaryDirectory(dir=disk.parent) as tmp:
                raw = Path(tmp) / 'export.raw'
                self.images.img('convert', '-f', 'qcow2', '-O', 'raw', disk, raw)
                with filesystem(raw) as fs:
                    selected = project_files(fs, files)
        return package.pack(info['title'], chapter, selected)

    def export(self, name, destination, files, chapter, *, expected_sha256=None):
        blob = self.preview(name, files, chapter)
        sha = reviewed(blob, expected_sha256)
        package.write(destination, blob)
        return sha

    def card(self, source, destination, *, expected_sha256=None):
        import nexus_fork_card
        blob = package.read(source)
        reviewed(blob, expected_sha256)
        write_page(destination, nexus_fork_card.render(blob))

    def course_preview(self, paths):
        if not 2 <= len(paths) <= 12:
            raise ValueError('Choose 2 to 12 reviewed lesson packages.')
        records = []
        size = 0
        for path in paths:
            blob = package.read(path)
            title, chapter, files = package.unpack(blob)
            size += len(blob)
            if size > 2 << 20:
                raise ValueError('A course can contain up to 2 MiB of packages.')
            if records and title != records[0]['title']:
                raise ValueError('All chapters need the same project title.')
            if not chapter.strip() or any(r['chapter'].strip().casefold() == chapter.strip().casefold() for r in records):
                raise ValueError('Give every chapter a distinct label, for example 01:20.')
            records.append(dict(path=Path(path), title=title, chapter=chapter, files=list(files),
                                sha256=reviewed(blob, None)))
        return sorted(records, key=lambda r: r['chapter'])

    def course(self, records, destination):
        import nexus_fork_card
        if not 2 <= len(records) <= 12:
            raise ValueError('Choose 2 to 12 chapters.')
        blobs = []
        for row in records:
            blob = package.read(row['path'])
            reviewed(blob, row['sha256'])
            blobs.append(blob)
        write_page(destination, nexus_fork_card.render_course(blobs))

    def list(self):
        records = []
        for folder in sorted(self.root.iterdir(), key=lambda item: item.name.casefold()):
            if folder.name.startswith('.') or not folder.is_dir():
                continue
            ws.independent(folder, directory=True)
            if not (folder / 'fork.json').is_file():
                continue
            info = self._profile(folder)
            disk = folder / 'desktop.qcow2'
            ws.independent(disk)
            entry = dict(name=ws.label(folder.name), ghost=info.get('ghost') is True, title=info['title'], chapter=info['chapter'], files=info['files'],
                         checkpoints=[], size=disk.stat().st_size, pending=(folder / 'pending-boot').exists(), running=False)
            with contextlib.ExitStack() as stack:
                try:
                    stack.enter_context(ws.locked(folder))
                except RuntimeError:
                    entry['running'] = True
                else:
                    entry['checkpoints'] = self.images.snapshots(disk)
            records.append(entry)
        return records

    def clone(self, source, new_name, checkpoint=None):
        with self.use(source) as (disk, boot, info):
            extra = []
            if checkpoint is not None:
                if ws.label(checkpoint) not in self.images.snapshots(disk):
                    raise ValueError('Unknown checkpoint.')
                extra = ['-l', 'snapshot.name=' + checkpoint]
            with self._publish(new_name, boot, info) as dest:
                self.images.img('convert', *extra, '-f', 'qcow2', '-O', 'qcow2', '-F', 'raw',
                                '-B', backing(info['base']), disk, dest)

    def checkpoint(self, name, label):
        with self.use(name) as (disk, _, _):
            return self.images.checkpoint(disk, ws.label(label))

    def rollback(self, name, label):
        with self.use(name) as (disk, _, info):
            if ws.label(label) not in self.images.snapshots(disk):
                raise ValueError('Unknown checkpoint.')
            old = 'undo-' + str(time.time_ns())
            # A failed snapshot apply must not alter the live disk. Use a sibling file
            # so the relative backing path remains identical before and after replace.
            with tempfile.NamedTemporaryFile(dir=disk.parent, suffix='.qcow2', delete=False) as f:
                tmp = Path(f.name)
            try:
                shutil.copyfile(disk, tmp)
                self.images.checkpoint(tmp, old)
                self.images.img('snapshot', '-a', label, tmp)
                self.images.img('check', '-q', '-f', 'qcow2', tmp)
                if old not in self.images.snapshots(tmp):
                    raise ValueError('Cannot verify the undo checkpoint.')
                tmp.replace(disk)
                disk.with_name('pending-boot').unlink(missing_ok=True)
            finally:
                tmp.unlink(missing_ok=True)
            return old

    @contextlib.contextmanager
    def session(self, name, *, monitor=None, tcg=False, ghost=None, live=False):
        """Hold the desktop lock until QEMU exits. Only the integration test passes a monitor."""
        if not build.QEMU.is_file():
            raise RuntimeError('Install QEMU for Windows in C:\\Program Files\\qemu first.')
        selected = self.ghost_model if ghost is None else ghost
        with (self.use(name) as (disk, kernel, info), tempfile.TemporaryDirectory(dir=self.root) as tmp,
              local_bridge(selected if info.get('ghost') is True or ghost is not None else False) as bridge):
            if live and (not bridge or monitor):
                raise ValueError('Ghost Live needs a visible desktop and an active Ghost connection.')
            opts = build.desktop_machine_options(str(disk).replace(',', ',,'), network=False,
                                                 root_format='qcow2', boot_image=kernel)
            opts[opts.index('virtio-vga,id=video0')] += ',xres=1280,yres=800'
            if monitor:
                opts[opts.index('sdl')] = 'none'
                opts.extend(['-qmp', monitor])
            if bridge:
                opts.extend(bridge.options)
            serial = Path(tmp) / 'console.log'
            cmd = [build.QEMU, *build.desktop_cpu_options(force_tcg=tcg), '-smp', '2', '-m', '2048', *opts,
                   '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', '-no-reboot', '-monitor', 'none',
                   '-serial', 'file:' + str(serial).replace(',', ',,'), '-name', 'Nexus Fork - ' + name]
            self.images.begin_boot(disk)
            with (Path(tmp) / 'qemu.log').open('wb') as log:
                with subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
                                      startupinfo=None if monitor else build.hidden_startup()) as proc:
                    try:
                        if bridge:
                            try:
                                bridge.start()
                            except OSError:
                                detail = (Path(tmp) / 'qemu.log').read_text(errors='replace').strip()[-360:]
                                raise RuntimeError('Could not open the Ghost connection. ' + detail) from None
                        if not monitor:
                            build.unthrottle(proc.pid)
                            build.reveal_window(proc, serial)
                        if live:
                            from nexus_ghost_live import live_bar
                            with live_bar(bridge, proc.pid, apps=info.get('live_apps') is True,
                                          chrome=info.get('chrome') is True):
                                yield proc, serial
                        else:
                            yield proc, serial
                    finally:
                        if proc.poll() is None:
                            proc.terminate()
                            try:
                                proc.wait(timeout=10)
                            except subprocess.TimeoutExpired:
                                proc.kill()
                                proc.wait()
            if proc.returncode != 33:
                detail = (Path(tmp) / 'qemu.log').read_text(errors='replace').strip()[-360:] if proc.returncode else ''
                raise RuntimeError('Shutdown was not confirmed. The pre-boot checkpoint is available. ' + detail)
            self.images.finish_boot(disk, proc.returncode)

    def launch(self, name, *, live=False):
        with self.session(name, live=live) as (proc, _):
            proc.wait()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, help='private library directory')
    parser.add_argument('--runtime', type=Path, help='trusted Aurora lab directory')
    action = parser.add_subparsers(dest='cmd')
    action.add_parser('list')
    course = action.add_parser('course')
    course.add_argument('destination', type=Path)
    course.add_argument('paths', nargs='+', type=Path)
    gui = action.add_parser('gui')
    gui.add_argument('source', nargs='?')
    gui.add_argument('--groq', action='store_true', help='open the Groq setup page')
    for verb in ('demo', 'create', 'import', 'launch', 'checkpoint', 'rollback', 'clone', 'export'):
        sub = action.add_parser(verb)
        sub.add_argument('name')
        if verb in ('checkpoint', 'rollback'):
            sub.add_argument('label')
        if verb == 'clone':
            sub.add_argument('new_name')
            sub.add_argument('--checkpoint')
        if verb in ('create', 'export'):
            sub.add_argument('--chapter', default='')
            if verb == 'create':
                sub.add_argument('--title', required=True)
                sub.add_argument('paths', type=Path, nargs='+')
            else:
                sub.add_argument('destination', type=Path)
                sub.add_argument('files', nargs='+', help='explicit guest project filenames')
        if verb == 'import':
            sub.add_argument('source')
    for verb in ('inspect', 'link', 'card'):
        sub = action.add_parser(verb)
        sub.add_argument('source')
        if verb == 'card':
            sub.add_argument('destination', type=Path)
    args = parser.parse_args(argv)
    try:
        store = Store(args.root, args.runtime)
        if args.cmd in (None, 'gui'):
            import nexus_fork_ui
            nexus_fork_ui.run(store, getattr(args, 'source', None), groq=getattr(args, 'groq', False))
        elif args.cmd == 'list':
            print(json.dumps(store.list(), indent=2))
        elif args.cmd == 'create':
            store.create(args.name, args.title, args.chapter, args.paths)
        elif args.cmd == 'demo':
            store.demo(args.name)
        elif args.cmd == 'launch':
            store.launch(args.name)
        elif args.cmd == 'checkpoint':
            store.checkpoint(args.name, args.label)
        elif args.cmd == 'clone':
            store.clone(args.name, args.new_name, args.checkpoint)
        elif args.cmd == 'rollback':
            print('Previous state saved as', store.rollback(args.name, args.label))
        elif args.cmd == 'import':
            store.import_package(args.name, args.source)
        elif args.cmd == 'inspect':
            print(json.dumps(store.inspect(args.source), indent=2))
        elif args.cmd == 'export':
            print(store.export(args.name, args.destination, args.files, args.chapter))
        elif args.cmd == 'link':
            print(store.link(args.source))
        elif args.cmd == 'course':
            store.course(store.course_preview(args.paths), args.destination)
        elif args.cmd == 'card':
            store.card(args.source, args.destination)
    except (ValueError, OSError, RuntimeError, ImportError) as exc:
        parser.error(str(exc))
    return 0


if __name__ == '__main__':
    sys.exit(main())
