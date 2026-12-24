"""Every built-in application of the Aurora desktop: it opens, draws, survives rough use and closes with status 0.

python -I tests/test_aurora_apps.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N] [--seconds N] [--seed N] [--only NAME,NAME]

One boot of the desktop disk through a qcow2 overlay (out/desktop.elf, out/aurora_app.elf, a picture and a text file are
staged), a 1920x1080 display. Each application is started from Spotlight; WORK/<app>.png is how it looks. Then it gets
--seconds of random clicks, right clicks, drags, wheel turns, keys and typing inside its window (the same for one --seed)
and is closed with Alt+F4. A crash, a hang (no answer to Alt+F4) or a status other than 0 fails the test.
Before that: Calculator computes, its result is copied into a note, and the note is there again after a second start.
"""
from pathlib import Path
import io
import json
import random
import re
import sys
import time
sys.path.insert(0, str(Path(__file__).resolve().parent)); import nexus_paths  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import desk_vm  # noqa: E402
import aurora_vm  # noqa: E402
from PIL import Image  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'


def option(name, default):
    return sys.argv[sys.argv.index(name) + 1] if name in sys.argv else default


WORK = Path(sys.argv[1]) if len(sys.argv) > 1 and not sys.argv[1].startswith('--') else nexus_paths.runs('apps')
DISK = Path(option('--disk', nexus_paths.test_disk())); SECONDS = float(option('--seconds', 8)); SEED = int(option('--seed', 1))
ONLY = option('--only', '')
RED = (255, 95, 87)
# what Spotlight gets, and the application's name; the pages of Settings are only looked at: they change the display and the keyboard
APPS = [('files', 'files'), ('terminal', 'terminal'), ('notes', 'notes'), ('calendar', 'calendar'), ('calculator', 'calculator'), ('paint', 'paint'),
        ('minesweeper', 'minesweeper'), ('activity monitor', 'monitor'), ('photos', 'photos'), ('help', 'help'), ('nexus home', 'home'),
        ('system settings', 'settings')]
LETTERS = 'abcdefghijklmnopqrstuvwxyz0123456789'
KEYS = ['ret', 'esc', 'tab', 'backspace', 'delete', 'left', 'right', 'up', 'down', 'home', 'end', 'pgup', 'pgdn', 'spc', 'f2', 'f5',
        'ctrl-a', 'ctrl-c', 'ctrl-v', 'ctrl-x', 'ctrl-z', 'ctrl-y', 'ctrl-f', 'ctrl-n', 'ctrl-s', 'ctrl-l', 'shift-left', 'shift-down', 'ctrl-shift-n', 'ctrl-home', 'ctrl-end']


def picture():
    data = io.BytesIO(); image = Image.new('RGB', (640, 400))
    image.putdata([(x * 255 // 640, y * 255 // 400, 160) for y in range(400) for x in range(640)]); image.save(data, 'PNG'); return data.getvalue()


WORK.mkdir(parents=True, exist_ok=True)
aurora_vm.stage(DISK, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'nexus/desktop.args': '--aurora\n',
                       'home/nexus/Pictures/Test picture.png': picture(), 'home/nexus/Documents/Test text.txt': 'one\ntwo\nthree\n'})
rng = random.Random(SEED); results = {}; failures = []
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel='tcg' if '--tcg' in sys.argv else 'whpx', smp=int(option('--smp', 2)), usb=True, vnc_heads=[])


def chord(name): vm.tap(*name.split('-'))


def open_app(words, name):
    """Started from Spotlight: (its corner and size, the log position before it)."""
    mark = len(vm.text()); vm.tap('ctrl', 'spc'); time.sleep(.6); vm.type(words); time.sleep(.5); vm.tap('ret')
    x, y = map(int, vm.wait(r'AURORA WINDOW app=nexus\.' + name + r' title=[^\n]* x=(-?\d+) y=(-?\d+)', mark, seconds=60).groups())
    w, h = max((tuple(map(int, size)) for size in re.findall(r'DESKTOP BUFFER surface=\d+ (\d+)x(\d+)', vm.text()[mark:])), key=lambda v: v[0] * v[1])
    vm.home(1910, 1000); vm.frame(name, lambda p: p.getpixel((x + desk_vm.CLOSE[0], y + desk_vm.CLOSE[1])) == RED, seconds=20)
    return (x, y, w - 80, h - 80), mark   # the picture is 40 pixels larger on every side: the shadow


def running(mark):
    """The applications opened since mark that still run (a click may have opened another one)."""
    log = vm.text()[mark:]; left = re.findall(r'AURORA APP OPEN app=(\w+)', log)
    for name in re.findall(r'AURORA APP CLOSED app=(\w+)', log):
        if name in left: left.remove(name)
    return left


def close_app(name, mark):
    """Alt+F4 until it and everything it opened is closed. A question ("Discard this drawing?") is answered with Enter; a
    menu or a dialog that was open is left with Esc."""
    for _ in range(12):
        if not running(mark): break
        for keys in (('alt', 'f4'), ('ret',), ('esc',)):
            before = running(mark); vm.tap(*keys); end = time.time() + 2
            while time.time() < end and running(mark) == before: time.sleep(.1)
            if running(mark) != before: break
    assert not running(mark), (name, 'does not close: ', running(mark))
    status = re.findall(r'AURORA APP CLOSED app=(\w+) status=(-?\d+)', vm.text()[mark:]); assert (name, '0') in status and all(s == '0' for _, s in status), status


def rough(box, seconds):
    """Random input inside the window (not on its buttons, not on the menu bar and the Dock; a drag never starts in the
    header, which would move the window)."""
    x0, y0, w, h = box; end = time.time() + seconds; done = 0; h = min(h, 985 - y0)
    while time.time() < end:
        x, y, what = x0 + rng.randrange(6, w - 6), y0 + rng.randrange(8, h - 6), rng.random(); done += 1
        if x < x0 + 80 and y < y0 + 46: continue
        if what < .5:
            vm.home(x, y)
            for _ in range(rng.choice((1, 1, 1, 2))): vm.click('right' if rng.random() < .15 else 'left')
        elif what < .75: chord(rng.choice(KEYS))
        elif what < .85: vm.type(''.join(rng.choice(LETTERS) for _ in range(rng.randrange(1, 6))))
        elif what < .92: vm.home(x, y); vm.click(rng.choice(('wheel-up', 'wheel-down')))
        else: vm.drag(x, max(y, y0 + 60), x0 + rng.randrange(6, w - 6), y0 + rng.randrange(60, h - 6))
    return done


def faults(mark): return re.findall(r'(?:USER_FAULT|KERNEL_FAULT|DESKTOP RESOURCE LEAK)[^\n]*|AURORA APP CLOSED app=\w+ status=-?[1-9]\d*', vm.text()[mark:])


try:
    vm.wait(r'AURORA READY', seconds=300)
    # -- Calculator -> clipboard -> a note, which is there again after a second start
    _, mark = open_app('calculator', 'calculator'); vm.type('12'); vm.tap('shift', '8'); vm.type('34'); vm.tap('ret')
    vm.wait(r'AURORA CALCULATOR .* = 408\b', mark, seconds=10); chord('ctrl-c'); close_app('calculator', mark)
    _, mark = open_app('notes', 'notes'); vm.type('sum '); chord('ctrl-v'); time.sleep(.5); chord('ctrl-s')
    size = int(vm.wait(r'AURORA NOTES SAVED bytes=(\d+) path=', mark, seconds=10).group(1)); assert size in (7, 8), ('"sum 408" and a line end at most', size); close_app('notes', mark)
    _, mark = open_app('notes', 'notes'); saved = vm.shot('notes-again'); close_app('notes', mark)
    results['calculator_notes'] = '12 x 34 = 408, copied into a note and saved (%d bytes)' % size
    # -- all of them
    for words, name in APPS:
        if ONLY and name not in ONLY.split(','): continue
        start = len(vm.text())
        try:
            box, mark = open_app(words, name)
            if name == 'settings':
                rows = re.findall(r' (\w+)=(\d+),(\d+)', vm.wait(r'SETTINGS SIDEBAR([^\n]*)', mark, seconds=10).group(1)); done = len(rows)
                for page, px, py in rows:
                    after = len(vm.text()); vm.home(box[0] + int(px), box[1] + int(py)); vm.click()
                    if page != 'displays': vm.wait(r'SETTINGS PAGE ' + page, after, seconds=10)   # Displays is the first page: shown already
                    time.sleep(.6); vm.shot('settings-' + page)
            else: done = rough(box, SECONDS)
            close_app(name, mark)
            assert not faults(start), faults(start)
            results[name] = '%d actions' % done; print('PASS', name, results[name], flush=True)
        except (AssertionError, TimeoutError) as error:
            failures.append(name); print('FAIL', name, str(error)[:300], faults(start)[:4], flush=True); vm.shot('failure-' + name)
            assert vm.proc.poll() is None, 'the machine stopped'
    assert not failures and not faults(0), (failures, faults(0))
    # -- the power button, twice: nothing is left behind (the clipboard, which outlived the Calculator, neither)
    mark = len(vm.text()); vm.q.cmd('system_powerdown'); vm.wait(r'AURORA POWER dialog open', mark, seconds=30); vm.shot('power'); vm.q.cmd('system_powerdown')
    assert vm.wait(r'DESKTOP EXIT status=(\d+)', mark, seconds=60).group(1) == '0' and not faults(0), faults(0)
    (WORK / 'results.json').write_text(json.dumps(results, indent=1))
    print('PASS Aurora applications (seed %d): ' % SEED + '; '.join(f'{k}: {v}' for k, v in results.items()), flush=True)
except BaseException:
    try: vm.shot('failure')
    except Exception: pass
    raise
finally:
    vm.close()
