"""Boot two private Nexus Fork desktops, edit a file and run the built-in Python example.
python -I tests/test_nexus_fork_boot.py WORK [--runtime LAB] [--tcg]
Windows only. Uses a new library under WORK. No networking or installed desktop.
"""
import argparse
from pathlib import Path
import shutil
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import qmp_local
from PIL import Image

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('work', type=Path)
parser.add_argument('--runtime', type=Path)
parser.add_argument('--kit', type=Path, help='test the extracted Windows kit')
parser.add_argument('--tcg', action='store_true')
args = parser.parse_args()
root = (args.kit or Path(__file__).resolve().parents[1]).resolve()
sys.path.insert(0, str(root / 'arch/x86_64'))
import nexus_fork as fork
import nexus_fork_package as package

work = args.work.resolve()
work.mkdir(exist_ok=True, parents=True)
store = fork.Store(work / 'library', args.runtime)


def boot(name, edit, cricket=False):
    monitor = qmp_local.QmpMonitor(work, timeout=15)
    with store.session(name, monitor=monitor.argument, tcg=args.tcg) as (proc, log):
        def wait(marker, seconds=45):
            end = time.monotonic() + seconds
            while time.monotonic() < end:
                text = log.read_text(errors='replace') if log.exists() else ''
                if 'KERNEL_FAULT' in text or 'USER_FAULT' in text:
                    raise AssertionError('Fault in guest')
                if marker in text:
                    print('PASS', name, marker, flush=True)
                    return
                if proc.poll() is not None:
                    break
                time.sleep(.15)
            raise AssertionError('Missing ' + marker + '\n' + text[-2000:])

        try:
            with monitor.open() as qmp:
                def key(code):
                    qmp.command('human-monitor-command', {'command-line': 'sendkey ' + code + ' 50'})
                    time.sleep(.17)

                def enter(line):
                    for c in line:
                        key({' ': 'spc', '.': 'dot', '>': 'shift-dot'}.get(c, c))
                    key('ret')

                def shot(label):
                    path = work / (name + '-' + label + '.ppm')
                    time.sleep(.65)
                    qmp.command('screendump', {'filename': str(path)})
                    with Image.open(path) as im:
                        im.save(path.with_suffix('.png'))
                    path.unlink()

                wait('AURORA READY', 115)
                wait('FORK READY')
                wait('AURORA APP OPEN app=fork')
                time.sleep(.9)
                shot('welcome')
                key('ret')
                wait('AURORA APP OPEN app=notes')
                time.sleep(.7)
                shot('notes')
                if edit:
                    key('ctrl-a')
                    for c in 'forked':
                        key(c)
                    key('ctrl-s')
                    wait('AURORA NOTES SAVED bytes=6 path=/home/nexus/Project/README.md', 20)
                key('alt-f4')
                wait('AURORA APP CLOSED app=notes status=0')
                time.sleep(.5)
                if edit or cricket:
                    for _ in range(3):
                        key('tab')
                    key('ret')
                    wait('AURORA PTY OPEN', 15)
                    time.sleep(.9)
                    script = 'score.py' if cricket else 'hello.py'
                    enter('python3 ' + script)
                    time.sleep(1)
                    shot('terminal')
                    enter('python3 ' + script + (' > result.txt' if cricket else ' > hello.sh'))
                    time.sleep(.9)
                    enter('exit')
                    wait('AURORA PTY CLOSED status=0', 20)
                qmp.command('system_powerdown')
                wait('AURORA POWER dialog open')
                time.sleep(.7)
                qmp.command('system_powerdown')
                assert proc.wait(timeout=90) == 33
                wait('DESKTOP EXIT status=0')
        finally:
            for src in (log, log.parent / 'qemu.log'):
                if src.exists():
                    shutil.copyfile(src, work / (name + '-' + src.name))


started = time.monotonic()
store.demo('Creator')
print('New desktop in %.2f s' % (time.monotonic() - started), store.list()[0]['size'], 'bytes', flush=True)
assert store.list()[0]['size'] < 2 << 20, 'New desktop should contain only project changes'
store.checkpoint('Creator', 'Start')
boot('Creator', True)
store.checkpoint('Creator', 'Edited')
draft = store.preview('Creator', ['README.md', 'hello.sh'], '12:40')
edited = package.unpack(draft)[2]
assert edited['README.md'] == b'forked', edited
assert edited['hello.sh'] == b'  Hello, Nexus!  1/3\n    Hello, Nexus!  2/3\n      Hello, Nexus!  3/3\n', edited
print('PASS Python guest output and saved Notes edit', flush=True)
share = work / 'check.nxfork'
selected = ['README.md', 'hello.py']
sha = store.export('Creator', share, selected, '18:20')
assert set(package.unpack(share.read_bytes())[2]) == set(selected)
store.import_package('Student', store.link(share), expected_sha256=sha)
boot('Student', False)
assert store.preview('Student', selected, '18:20') == share.read_bytes()
started = time.monotonic()
store.clone('Creator', 'Copy', 'Edited')
print('Forked checkpoint in %.2f s' % (time.monotonic() - started), flush=True)
assert (store.root / 'Copy/desktop.qcow2').stat().st_size < 10 << 20, 'Clone copied the whole runtime'
started = time.monotonic()
undo = store.rollback('Creator', 'Start')
print('Restored in %.2f s' % (time.monotonic() - started), flush=True)
assert package.unpack(store.preview('Creator', list(fork.DEMO), '12:40'))[2] == fork.DEMO
assert store.preview('Copy', ['README.md', 'hello.sh'], '12:40') == draft
store.rollback('Creator', undo)
assert store.preview('Creator', ['README.md', 'hello.sh'], '12:40') == draft
assert not any(r['pending'] for r in store.list())
print('PASS offline lesson transfer, private clone, rollback and undo')

if args.kit:
    src = root / 'Lessons' / 'Cricket-1240.nxfork'
    title, at, files = package.unpack(package.read(src))
    assert at == '12:40' and title == 'The last over'
    # Declare a separate output file so that only this exact name is eligible for export.
    exercise = package.pack(title, at, {**files, 'result.txt': b''})
    store.import_package('Cricket', package.link(exercise))
    boot('Cricket', False, cricket=True)
    output = package.unpack(store.preview('Cricket', ['result.txt'], at))[2]['result.txt']
    assert b'Ball 6  |  +6  |  Need 1 off 0' in output and b'Try again.' in output, output
    print('PASS kit lesson Python scoreboard and end-of-over challenge')
