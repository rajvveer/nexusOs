"""Check local Ghost approvals and fixed Guide actions in a fresh, hidden Fork demo.

python -I -B -u tests/test_nexus_ghost_actions_boot.py WORK (--kit KIT | --runtime LAB)
"""
import argparse
from contextlib import nullcontext
from pathlib import Path
import re
import shutil
import sys
import tempfile
import threading
import time
from types import SimpleNamespace
from unittest.mock import patch

from PIL import Image, ImageChops

sys.path.insert(0, str(Path(__file__).resolve().parent))
import qmp_local

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('work', type=Path)
source = parser.add_mutually_exclusive_group(required=True)
source.add_argument('--kit', type=Path)
source.add_argument('--runtime', type=Path)
parser.add_argument('--tcg', action='store_true')
args = parser.parse_args()
root = (args.kit or Path(__file__).resolve().parents[1]).resolve()
sys.path.insert(0, str(root / 'arch/x86_64'))
import nexus_fork as fork
import nexus_ghost as ghost
import nexus_ghost_guide as guide

work = args.work.resolve()
work.mkdir(mode=0o700, parents=True, exist_ok=True)
library = work / 'library'
library.mkdir(mode=0o700)
store = fork.Store(library, args.runtime)
note = 'Buy Milk!'
edit = 'answer = 42'


def exercise(qmp, proc, log, bridge_request):
    # Guide borrows the already open test monitor. No model proposes input.
    control = SimpleNamespace(open=lambda: nullcontext(qmp))
    cancel = threading.Event()

    def console():
        bridge_request.assert_not_called()
        text = log.read_text(errors='replace') if log.exists() else ''
        if 'KERNEL_FAULT' in text or 'USER_FAULT' in text:
            raise AssertionError('Guest fault\n' + text[-2000:])
        return text

    def wait(pattern, start=0, seconds=20):
        deadline = time.monotonic() + seconds
        while True:
            text = console()
            match = re.search(pattern, text[start:])
            if match:
                print('PASS', match[0])
                return match
            if proc.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError('Missing ' + pattern + '\n' + text[-2000:])
            time.sleep(.15)

    def window(app, start=0):
        match = wait(r'AURORA WINDOW app=nexus\.' + app + r' title=.* x=(-?\d+) y=(-?\d+)', start)
        return tuple(map(int, match.groups()))

    def key(code):
        qmp.command('human-monitor-command', {'command-line': 'sendkey ' + code + ' 50'})
        time.sleep(.17)

    def shot(label):
        time.sleep(.7)
        path = work / (label + '.png')
        qmp.command('screendump', {'filename': str(path), 'format': 'png'})
        with Image.open(path) as frame:
            return frame.convert('RGB')

    def approve(prompt, app):
        start = len(console())
        for char in prompt:
            key(guide.CHARS[char])
        key('ret')
        wait('GHOST RESPONSE', start)
        shot(app + '-approval')
        for _ in range(4):
            key('tab')
        opened = 'AURORA APP OPEN app=' + app
        assert opened not in console()[start:], 'Action ran before approval'
        key('ret')
        wait(opened, start)
        window(app, start)
        if app == 'settings':
            wait('SETTINGS PAGE sound', start)
        shot(app)

    def close(app):
        start = len(console())
        key('alt-f4')
        wait('AURORA APP CLOSED app=' + app + ' status=0', start)
        time.sleep(.5)

    def step(action, reason, **fields):
        start = len(console())
        guide.execute(control, dict(action=action, reason=reason, **fields), size, cancel)
        time.sleep(.25)
        return start

    wait('AURORA READY', seconds=150)
    wait('FORK READY')
    fx, fy = window('fork')
    size = shot('demo').size
    key('ctrl-shift-spc')
    wait('GHOST READY')
    window('ghost')
    time.sleep(.7)
    approve('bhai sound settings kholo', 'settings')
    close('settings')
    for state, command in ((1, 'dnd on'), (0, 'dnd off')):
        key('ctrl-n')
        start = len(console())
        for char in command:
            key(guide.CHARS[char])
        key('ret')
        wait('GHOST RESPONSE', start)
        assert 'AURORA DND' not in console()[start:]
        for _ in range(4):
            key('tab')
        key('ret')
        wait(rf'AURORA DND uid=\d+ on={state}', start)
        time.sleep(.35)
    key('ctrl-n')
    approve('create a note: ' + note, 'notes')
    close('notes')
    close('ghost')

    # The demo file list starts at y=248, with 48 px rows. Use the live
    # window origin so placement and screen resolution can vary.
    start = step('double_click', 'Open hello.py in Notes', x=fx + 150, y=fy + 248 + 48 + 24)
    wait('AURORA APP OPEN app=notes', start)
    x, y = window('notes', start)
    before = shot('hello')
    step('right_click', 'Open the editor menu', x=x + 240, y=y + 200)
    after = shot('editor-menu')
    # Check inside the menu, clear of the pointer, text cursor and clock.
    box = (x + 275, y + 225, x + 360, y + 335)
    assert ImageChops.difference(before.crop(box), after.crop(box)).getbbox(), 'No context menu'
    step('key', 'Dismiss the editor menu', value='escape')
    step('key', 'Select the demo text', value='ctrl+a')
    step('type', 'Replace the demo text', value=edit)
    start = step('key', 'Save hello.py', value='ctrl+s')
    wait(rf'AURORA NOTES SAVED bytes={len(edit)} path=/home/nexus/Project/hello\.py', start)
    shot('saved')

    start = step('drag', 'Move Notes by its title bar', x=x + 240, y=y + 24,
                 end_x=x + 320, end_y=y + 64)
    moved = wait(r'AURORA MOVED app=nexus\.notes x=(-?\d+) y=(-?\d+)', start)
    assert int(moved[1]) > x + 30, 'Notes did not move to the right'
    for number in (2, 1):
        start = step('key', 'Switch workspace', value=f'win+{number}')
        wait(f'AURORA WORKSPACE {number}', start)
        shot(f'workspace-{number}')

    qmp.command('system_powerdown')
    wait('AURORA POWER dialog open')
    time.sleep(.7)
    qmp.command('system_powerdown')
    assert proc.wait(timeout=90) == 33
    wait('DESKTOP EXIT status=0')


def verify_files():
    # Read only the synthetic guest disk after the VM has shut down.
    with store.use('Demo') as (disk, _, _), tempfile.TemporaryDirectory(dir=work) as tmp:
        raw = Path(tmp) / 'demo.raw'
        store.images.img('convert', '-f', 'qcow2', '-O', 'raw', disk, raw)
        with fork.filesystem(raw) as fs:
            assert fork.project_files(fs, ['hello.py'])['hello.py'] == edit.encode()
            directory = fs.lookup_dir(['home', 'nexus', 'Documents', 'Notes'])
            entries = [entry for name, _, _, entry, _ in fs.named_entries(directory)
                       if re.fullmatch(r'Ghost-[0-9a-f]{16}\.txt', name)]
            assert len(entries) == 1, f'Expected one new note, found {len(entries)}'
            entry = entries[0]
            first = int.from_bytes(entry[20:22], 'little') << 16 | int.from_bytes(entry[26:28], 'little')
            length = int.from_bytes(entry[28:32], 'little')
            assert fs.read_chain(first, length) == note.encode(), 'Incorrect note body'
    print('PASS saved hello.py and preserved note case and punctuation')


store.demo('Demo')
assert store.list()[0]['ghost']
monitor = qmp_local.QmpMonitor(work, timeout=15)
# Block all bridge responses, including model, speech, screen and consent UI.
with patch.object(ghost.Bridge, '_respond') as bridge_request:
    with store.session('Demo', monitor=monitor.argument, tcg=args.tcg) as (proc, log):
        try:
            with monitor.open() as qmp:
                exercise(qmp, proc, log, bridge_request)
        finally:
            for src in (log, log.parent / 'qemu.log'):
                if src.exists():
                    shutil.copyfile(src, work / src.name)
    monitor.cleanup(proc)
    bridge_request.assert_not_called()
verify_files()
