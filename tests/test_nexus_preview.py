"""python -I tests/test_nexus_preview.py [--disk disposable-desktop.img]"""
import argparse
import contextlib
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'arch/x86_64'), str(ROOT / 'tests')]
import build
import nexus_engine
import nexus_paths
import nexus_preview as preview
import qmp_local


def check_options(work):
    folder = work / 'sample'
    folder.mkdir()
    (folder / 'sample').write_text('nexus\n')
    (folder / '.env').write_text('omit')
    (folder / 'node_modules').mkdir()
    (folder / 'node_modules/pkg').write_text('omit')
    assert preview.project_files(folder) == {'sample': folder / 'sample'}
    assert preview.project_files(folder / 'sample') == {'sample': folder / 'sample'}
    for name in ['..', 'a\\b', 'drive:', 'foo.', 'x\n', 'a/b']:
        try:
            preview.component(name)
        except ValueError:
            continue
        raise AssertionError(name)
    for graphics, device in [('cpu', 'virtio-vga,'), ('virgl', 'virtio-vga-gl,'), ('venus', 'venus=on')]:
        options = preview.machine(build, work / 'scratch.qcow2', graphics)
        assert '-netdev' not in options and options[options.index('-nic') + 1] == 'none'
        assert any(device in item for item in options)
        assert any('id=root' in item and 'format=qcow2' in item for item in options)
    assert '-netdev' in preview.machine(build, 'disk', network=True)
    runtime = work / 'artifacts'
    runtime.mkdir()
    digests = {}
    for name in ('nexus64.img', 'desktop.elf', 'aurora_app.elf'):
        (runtime / name).write_bytes(name.encode())
        digests[name] = hashlib.sha256(name.encode()).hexdigest()
    (runtime / 'sha256.json').write_text(json.dumps(digests))
    boot = preview.verified_runtime(runtime).OUT / 'nexus64.img'
    assert any(str(boot) in part for part in preview.machine(build, 'disk', boot_image=boot))
    boot.write_bytes(b'wrong image')
    try:
        preview.verified_runtime(runtime)
    except ValueError:
        pass
    else:
        raise AssertionError('Accepted mismatched kernel')
    print('PASS native runtime selection and checksum rejection')
    print('PASS project selection, FAT names, graphics, network and disk mode')
    return folder


def smoke(work, disk, project, engine=None):
    nexus_paths.refuse_user_disk(disk)
    before = disk.stat()
    overlay = work / 'preview.qcow2'
    preview.stage(build, disk, overlay, project, extra=engine)
    serial = work / 'serial.log'
    machine = preview.machine(build, overlay, network=bool(engine))
    machine[machine.index('sdl')] = 'none'
    monitor = qmp_local.QmpMonitor(work)
    proc = subprocess.Popen([build.QEMU, *build.desktop_cpu_options(), '-smp', '4', '-m', '3072',
                             *machine, '-audiodev', 'none,id=snd0', '-device', 'AC97,audiodev=snd0',
                             '-serial', f'file:{serial}', '-qmp', monitor.argument, '-no-reboot'])

    def wait_for(marker, seconds=20):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            log = serial.read_text(errors='replace') if serial.exists() else ''
            assert 'USER_FAULT' not in log and 'KERNEL_FAULT' not in log
            if marker in log:
                print('PASS', marker, flush=True)
                return
            if proc.poll() is not None:
                break
            time.sleep(.25)
        raise AssertionError('Missing ' + marker)

    try:
        with monitor.open() as qmp:
            def key(code):
                qmp.command('human-monitor-command', {'command-line': 'sendkey ' + code + ' 45'})
                time.sleep(.14)

            def enter(text):
                for char in text:
                    key({' ': 'spc', '|': 'shift-backslash', '/': 'slash', '-': 'minus', '.': 'dot', ':': 'shift-semicolon'}.get(char, char))
                key('ret')
                time.sleep(.8)

            def launch(name):
                key('alt-f4')
                time.sleep(1)
                key('ctrl-spc')
                time.sleep(.6)
                enter(name)
                wait_for('AURORA APP OPEN app=' + name)

            wait_for('AURORA READY persistent desktop', 100)
            wait_for('AURORA PTY OPEN')
            time.sleep(2)
            enter('cat sample | grep nexus')
            enter('/bin/aurora-app isolate grep nexus sample')
            if engine:
                enter('docker run --rm --network none -v /project:/work:ro nexus-local /bin/busybox cat /work/sample | grep nexus')
            enter('exit')
            wait_for('AURORA PTY CLOSED status=0')
            launch('files')
            time.sleep(1)
            key('ctrl-n')
            enter('previewfixture' + str(time.time_ns()))
            wait_for('AURORA FILES Folder created.')
            key('ret')
            time.sleep(.4)
            key('ctrl-n')
            enter('sample')
            key('ctrl-n')
            enter('newdir')
            key('f2')
            enter('trial')
            wait_for('AURORA FILES Renamed.')
            key('delete')
            key('ret')
            wait_for('AURORA FILES Moved to this folder')
            key('ctrl-b')
            key('ret')
            wait_for('AURORA FILES Restored')
            key('backspace')
            key('ctrl-f')
            enter('sample')
            key('ctrl-c')
            key('esc')
            key('ctrl-f')
            enter('trial')
            key('ret')
            key('ctrl-v')
            wait_for('AURORA FILES Completed.')
            launch('monitor')
            wait_for('AURORA MONITOR processes=')
            key('alt-f4')
            time.sleep(1)
            qmp.command('human-monitor-command', {'command-line': 'sendkey meta_l 1000'})
            time.sleep(.25)
            qmp.command('input-send-event', {'events': [
                {'type': 'btn', 'data': {'down': down, 'button': 'wheel-down'}} for down in (True, False)]})
            wait_for('AURORA WORKSPACE 2')
            qmp.command('quit')
        proc.wait(timeout=8)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        monitor.cleanup(proc)
    assert (before.st_size, before.st_mtime_ns) == (disk.stat().st_size, disk.stat().st_mtime_ns)
    print('PASS temporary desktop, unchanged base size and modification time')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', type=Path)
    parser.add_argument('--engine', action='store_true', help='test a paired engine on a network-enabled disposable disk')
    args = parser.parse_args()
    if args.engine and not args.disk:
        parser.error('--engine needs a disposable --disk')
    with tempfile.TemporaryDirectory(prefix='preview-tests-') as tmp:
        work = Path(tmp)
        project = check_options(work)
        if args.disk:
            with nexus_engine.companion(build, preview.project_files(project)) if args.engine else contextlib.nullcontext() as engine:
                smoke(work, args.disk.resolve(), project, engine)
