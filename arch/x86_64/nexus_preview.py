"""Run a disposable Aurora desktop on a copy-on-write overlay of a stopped FAT32 disk."""
import argparse
import contextlib
import importlib.util
import hashlib
import json
from types import SimpleNamespace
import os
from pathlib import Path
import secrets
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
MAX_FILES = 2048
MAX_BYTES = 64 << 20


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


def component(name):
    if (not name or name in ('.', '..') or name.endswith((' ', '.')) or len(name) > 180 or
            any(ord(c) < 32 or c in '<>:"/\\|?*' for c in name)):
        raise ValueError(f'Invalid FAT name {name!r}')
    return name


def project_files(source):
    """Import regular files only. Skip hidden data, secrets and dependency caches."""
    files, names = {}, set()
    total = 0

    def visit(path, prefix, depth):
        nonlocal total
        if path.is_symlink() or getattr(path, 'is_junction', lambda: False)() or getattr(path.stat(), 'st_file_attributes', 0) & 1024:
            raise ValueError(f'Links and reparse points are unsupported in previews ({path.name})')
        if depth > 16:
            raise ValueError('Project nesting exceeds 16 levels')
        if path.is_dir():
            for child in sorted(path.iterdir()):
                if (child.name.startswith('.') or child.name.lower() in ('node_modules', '__pycache__', 'venv', 'id_rsa', 'id_ed25519')
                        or child.suffix.lower() in ('.pem', '.key', '.pfx', '.p12')):
                    continue
                name = prefix + component(child.name)
                if name.casefold() in names:
                    raise ValueError(f'Duplicate FAT name {name!r}')
                names.add(name.casefold())
                if len(names) > MAX_FILES:
                    raise ValueError(f'Project exceeds {MAX_FILES} entries')
                visit(child, name + '/', depth + 1)
        elif path.is_file():
            name = prefix[:-1] if prefix else component(path.name)
            total += path.stat().st_size
            if total > MAX_BYTES:
                raise ValueError('Project exceeds 64 MiB')
            files[name] = path
        else:
            raise ValueError(f'Expected a regular file or directory ({path})')

    visit(source.absolute(), '', 0)
    if not files:
        raise ValueError('No project files selected')
    return files


def add_tools(parser):
    parser.add_argument('--rootfs', metavar='TAR_OR_BUSYBOX', help='stage a trusted Docker export/save or the pinned BusyBox example')
    parser.add_argument('--voice', action='store_true', help='include the offline English speech recognizer')
    parser.add_argument('--cloud', action='store_true', help='add the cloud provider client')


def tool_files(rootfs=None, cloud=False, voice=False):
    files = {}
    if rootfs:
        engine = module('rootfs_engine', HERE / 'nexus_engine.py')
        files.update(module('rootfs_import', HERE / 'nexus_rootfs.py').files(rootfs, engine))
    if voice:
        files.update(module('voice', HERE / 'nexus_voice.py').files())
    if cloud:
        files.update(module('cloud_provider', HERE / 'nexus_cloud.py').files())
        files['usr/bin/nexus-cloud'] = b'#!/bin/sh\nexec /bin/aurora-app cloud "$@"\n'
    return files


def stage(build, disk, overlay, project=None, app=None, extra=None):
    aurora = module('preview_aurora', HERE / 'aurora.py')
    aurora.require_idle([disk])
    fs = aurora.fat.Fat32(disk, readonly=True)
    try:
        aurora.read(fs, 'nexus/desktop.args')
        if extra and 'usr/bin/nexus-run' in extra and fs.find_name(fs.lookup_dir(['nexus']), 'native-root'):
            raise ValueError('This disk already has a native root. Choose a fresh source disk.')
        folder = 'home/nexus/lab-' + secrets.token_hex(4)
        if project and fs.find_name(fs.lookup_dir(['home', 'nexus']), folder.rsplit('/', 1)[1]):
            raise ValueError('Preview folder already exists, try again')
    finally:
        fs.close()
    files = {'sbin/init': build.OUT / 'desktop.elf', 'bin/aurora-app': build.OUT / 'aurora_app.elf'}
    args = ['--aurora']
    if project:
        for relative, source in project_files(project).items():
            files[folder + '/' + relative] = source
        app = app or ('files' if project.is_file() else 'shell')
    if app:
        args += ['/bin/aurora-app', app]
        if project:
            args.append('/' + folder)
    files['nexus/desktop.args'] = '\n'.join(args) + '\n'
    if extra:
        files.update(extra)
    if overlay.exists() or overlay.is_symlink():
        raise FileExistsError(overlay)
    helper = module('preview_stage', ROOT / 'tests/overlay_stage.py')
    helper.stage(disk, overlay, files)
    return folder if project else None


def verified_runtime(source):
    source = source.resolve(strict=True)
    expected = json.loads((source / 'sha256.json').read_text(encoding='utf-8'))
    actual = {name: hashlib.sha256((source / name).read_bytes()).hexdigest()
              for name in ('nexus64.img', 'desktop.elf', 'aurora_app.elf')}
    if expected != actual:
        raise ValueError('Kernel or desktop checksum mismatch')
    return SimpleNamespace(OUT=source)


def machine(build, disk, graphics='cpu', network=False, boot_image=None):
    return build.desktop_machine_options(str(disk).replace(',', ',,'), gpu=graphics == 'virgl',
                                         vulkan=graphics == 'venus', network=network, root_format='qcow2', boot_image=boot_image)


def main(build, argv):
    parser = argparse.ArgumentParser(description=__doc__)
    add_tools(parser)
    parser.add_argument('--disk', type=Path, default=build.OUT / 'desktop64.img')
    inputs = parser.add_mutually_exclusive_group()
    inputs.add_argument('--build', action='store_true', help='rebuild the Aurora binaries first')
    inputs.add_argument('--runtime', type=Path, help='use a prebuilt native kernel and Aurora with sha256.json')
    parser.add_argument('--graphics', choices=('cpu', 'virgl', 'venus'), default='cpu')
    parser.add_argument('--cpus', type=int, choices=range(1, 5), default=build.desktop_cpu_count())
    parser.add_argument('--memory', type=int, default=0, help='guest memory in MiB, 1024 to 16384')
    parser.add_argument('--plugins', action='store_true', help='include Docker Compose and Buildx')
    parser.add_argument('--engine', action='store_true', help='pair with a disposable Docker Engine VM, requires --network')
    parser.add_argument('--engine-store', help='preserve the paired Docker data on a named disk')
    parser.add_argument('--docker', action='store_true', help='stage the Docker CLI for an existing engine')
    parser.add_argument('--rar', action='store_true', help='stage the pinned RAR runtime')
    parser.add_argument('--network', action='store_true', help='enable QEMU user networking')
    parser.add_argument('--project', type=Path, help='copy a trusted local project or app into the session')
    parser.add_argument('--open', choices=('files', 'shell', 'monitor', 'terminal', 'photos', 'home', 'notes'))
    parser.add_argument('--check', action='store_true', help='stage and check the disk without starting the VM')
    options = parser.parse_args(argv)
    if options.memory and not 1024 <= options.memory <= 16384:
        parser.error('Expected 1024 to 16384 MiB')
    if options.engine_store and not options.engine:
        parser.error('--engine-store requires --engine')
    if options.plugins and not (options.engine or options.docker):
        parser.error('--plugins requires --engine or --docker')
    if options.engine and (not options.network or options.docker or options.check):
        parser.error('Use --engine with --network and without --docker or --check')
    if options.project and options.open in ('monitor', 'home', 'notes'):
        parser.error('Select files, photos, terminal or shell to open a project')
    try:
        disk = options.disk.resolve(strict=True)
        if options.build:
            module('preview_build', HERE / 'aurora.py').build()
        source = verified_runtime(options.runtime) if options.runtime else build
        boot = source.OUT / 'nexus64.img'
        if not boot.is_file():
            parser.error('Build the kernel with build.bat x64 build first')
        venus = options.graphics == 'venus'
        qemu, env = build.venus_qemu() if venus else (build.QEMU, os.environ.copy())
        env.pop('QEMU_SDL_HIDDEN', None)
        with contextlib.ExitStack() as sessions, tempfile.TemporaryDirectory(prefix='nexus-preview-') as work:
            overlay = Path(work) / 'preview.qcow2'
            runtime = tool_files(options.rootfs, options.cloud, options.voice)
            if options.plugins:
                runtime.update(module('docker_plugins', HERE / 'nexus_engine.py').plugin_files())
            if options.rar:
                runtime.update(module('preview_rar', HERE / 'rar_runtime.py').files())
            if options.engine:
                engine = module('preview_engine', HERE / 'nexus_engine.py')
                files = project_files(options.project) if options.project else None
                runtime.update(sessions.enter_context(engine.companion(build, files, store=options.engine_store)))
            if options.docker:
                runtime['usr/bin/docker'] = module('preview_docker', HERE / 'nexus_engine.py').client()
            folder = stage(source, disk, overlay, options.project, options.open, runtime)
            if folder:
                print('Temporary project in /' + folder)
            if options.check:
                print('Preview overlay checked successfully.')
                return 0
            print('Temporary desktop. All guest changes disappear on exit.', flush=True)
            cmd = [qemu, *build.desktop_cpu_options(vulkan=venus), '-smp', str(options.cpus),
                   '-m', str(build.desktop_memory_mb(options.memory)), *machine(build, overlay, options.graphics, options.network, boot),
                   '-name', 'NexusOS - Temporary preview', *build.desktop_audio_options(), '-serial', 'null',
                   '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', '-no-reboot']
            rc = subprocess.run(cmd, env=env).returncode
            return 0 if rc in (0, 33) else rc
    except (ValueError, RuntimeError, OSError) as exc:
        parser.error(str(exc))
