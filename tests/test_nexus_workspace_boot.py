"""Exercise Home, Notes, four clean boots and a restored workspace on disposable disks."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'arch/x86_64'), str(ROOT / 'tests')]
import build
import nexus_paths
import nexus_workspace
import qmp_local


def boot_once(work, store, name, expected=None, save=None, screenshot=None, tools=False, voice=False):
    work.mkdir()
    with store.use(name) as (disk, kernel):
        store.begin_boot(disk)
        options = build.desktop_machine_options(str(disk).replace(',', ',,'), network=False,
                                                 root_format='qcow2', boot_image=kernel)
        options[options.index('sdl')] = 'none'
        monitor = qmp_local.QmpMonitor(work)
        serial = work / 'session.log'
        proc = subprocess.Popen([build.QEMU, *build.desktop_cpu_options(), '-m', '3072', '-smp', '4',
                                 *options, '-audiodev', 'none,id=snd0', '-device', 'AC97,audiodev=snd0',
                                 '-serial', f'file:{serial}', '-qmp', monitor.argument,
                                 '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', '-no-reboot'])

        def wait(marker, timeout=30, count=1):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                log = serial.read_text(errors='replace') if serial.exists() else ''
                assert 'USER_FAULT' not in log and 'KERNEL_FAULT' not in log
                if log.count(marker) >= count:
                    print('PASS', name, marker, flush=True)
                    return
                if proc.poll() is not None:
                    break
                time.sleep(.2)
            raise AssertionError('Missing ' + marker)

        try:
            with monitor.open() as qmp:
                def key(code):
                    qmp.command('human-monitor-command', {'command-line': 'sendkey ' + code + ' 45'})
                    time.sleep(.16)

                def enter(line):
                    for c in line:
                        key({' ': 'spc', '-': 'minus', '.': 'dot', '/': 'slash', '|': 'shift-backslash',
                             "'": 'apostrophe', '$': 'shift-4', '&': 'shift-7'}.get(c, c))
                    key('ret')
                    time.sleep(.8)

                def close():
                    key('alt-f4')
                    time.sleep(1)

                wait('AURORA APP OPEN app=home', 120)
                time.sleep(5)
                if screenshot:
                    from PIL import Image
                    qmp.command('screendump', {'filename': str(work / 'home.ppm')})
                    with Image.open(work / 'home.ppm') as im, screenshot.open('xb') as target:
                        im.save(target, 'PNG')
                if expected:
                    key('4')
                    wait('AURORA PTY OPEN')
                    time.sleep(1.5)
                    enter('grep -x ' + expected * 2 + ' notes.txt')
                    enter('exit')
                    wait('AURORA PTY CLOSED status=0')
                    wait('AURORA APP CLOSED app=shell status=0')   # the window goes with its last shell
                else:
                    for shortcut, program in [('5', 'monitor'), ('1', 'files'), ('3', 'photos'),
                                              ('6', 'network'), ('7', 'settings'), ('8', 'help')]:
                        key(shortcut)
                        wait('AURORA APP OPEN app=' + program)
                        time.sleep(1)
                        if program == 'monitor':
                            wait('AURORA MONITOR processes=')
                        if program == 'files':
                            key('ctrl-l')
                            key('slash')
                            enter('home')
                            wait('AURORA FILES FOLDER path=/home items=')
                            key('left')
                            wait('AURORA FILES FOLDER path=/home/nexus items=')
                            key('right')
                        close()
                        wait('AURORA APP CLOSED app=' + program + ' status=0')
                    if tools:
                        key('4')
                        wait('AURORA PTY OPEN')
                        time.sleep(1.5)
                        # The pipeline verifies BusyBox actually ran in the new PID namespace.
                        check = 'nexus-run /bin/busybox sh -c \'echo $$\' | grep -x 1 && nexus-cloud help'
                        if voice:
                            check += " && nexus-voice --ask 'what is seven times six' | grep 42"
                        enter(check)
                        enter('exit')
                        wait('AURORA PTY CLOSED status=0')
                        wait('AURORA APP CLOSED app=shell status=0')   # the window goes with its last shell
                        key('ctrl-spc')
                        time.sleep(.5)
                        enter('ram kitni hai')
                        wait('AURORA APP OPEN app=monitor', 20, count=2)
                        close()
                if save:
                    key('2')
                    wait('AURORA APP OPEN app=notes')
                    time.sleep(1)
                    key('ctrl-a')
                    for c in save:
                        key(c)
                    for code in ['ctrl-a', 'ctrl-c', 'end', 'ctrl-v', 'ctrl-z', 'ctrl-y', 'ret', 'ctrl-s']:
                        key(code)
                    wait(f'AURORA NOTES SAVED bytes={2 * len(save) + 1} path=')
                    key('x')   # Notes saves by itself: undone, the note ends as it was saved
                    key('ctrl-z')
                    key('alt-f4')
                    wait('AURORA APP CLOSED app=notes status=0')
                qmp.command('system_powerdown')
                wait('AURORA POWER dialog open')
                time.sleep(.6)
                qmp.command('system_powerdown')
                assert proc.wait(timeout=120) == 33
                wait('DESKTOP EXIT status=0')
                store.finish_boot(disk, proc.returncode)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            monitor.cleanup(proc)
        store.img('check', '-q', '-f', 'qcow2', disk)


def exercise(work, disk, screenshot, runtime, tools, size_gib=None, voice=False):
    nexus_paths.refuse_user_disk(disk)
    before = disk.stat()
    store = nexus_workspace.Store(build, work / 'workspaces')
    store.create('daily', disk, runtime=runtime, rootfs='busybox' if tools else None, rar=tools, cloud=tools, size_gib=size_gib, voice=voice)
    with store.use('daily') as (live, kernel):
        assert store.inspect(live)['virtual-size'] == max(before.st_size, (size_gib or 0) << 30)
    boot_once(work / 'first', store, 'daily', save='aurora', screenshot=screenshot, tools=tools, voice=voice)
    with store.use('daily') as (live, kernel):
        store.checkpoint(live, 'saved')
    boot_once(work / 'second', store, 'daily', expected='aurora', save='changed')
    with store.use('daily') as (live, kernel):
        store.restore(live, kernel, 'saved', 'restored')
    boot_once(work / 'third', store, 'restored', expected='aurora')
    boot_once(work / 'fourth', store, 'daily', expected='changed')
    after = disk.stat()
    assert (before.st_size, before.st_mtime_ns) == (after.st_size, after.st_mtime_ns)
    print('PASS saved notes, reboot, restore to a new workspace and preserved original')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', type=Path, required=True, help='disposable FAT32 desktop copy')
    parser.add_argument('--screenshot', type=Path, help='optional new PNG file for the Home screen')
    parser.add_argument('--size-gib', type=int, help='minimum virtual disk capacity to verify')
    parser.add_argument('--voice', action='store_true', help='include the offline voice assistant check with --tools')
    parser.add_argument('--tools', action='store_true', help='include RAR, BusyBox namespace, Spotlight and cloud checks')
    parser.add_argument('--runtime', type=Path, help='optional prebuilt kernel and Aurora directory')
    parser.add_argument('--temp-dir', type=Path, help='directory with room for two guest disks')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='home-test-', dir=args.temp_dir) as temp:
        exercise(Path(temp), args.disk.resolve(strict=True), args.screenshot, args.runtime, args.tools, args.size_gib, args.voice)
