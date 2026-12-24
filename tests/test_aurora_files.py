"""Files: the Trash (arch/x86_64/aurora_trash.c, freedesktop.org Trash specification) driven like a user.

python -I tests/test_aurora_files.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; a qcow2 overlay holds this tree's desktop.elf/aurora-app and /home/nexus/trashtest with
a.txt and b.txt) boots with Files on that folder as the desktop's application:
  Delete moves a.txt, then b.txt to the Trash (Trash/files + info/*.trashinfo); the "Trash" button shows both;
  Enter ("Put Back") restores a.txt to /home/nexus/trashtest/a.txt; Delete twice deletes b.txt for good (one press only
  asks); Notes: Ctrl+R replaces, Ctrl+F finds, Ctrl+S saves (which starts the second part);
round 2 (aurora_files_more.c, aurora_mime.c, aurora_archive.c), Files on /home/nexus/ftest:
  Ctrl+F "needle" finds one file by name and one by content (below the folder); Backspace leaves the search;
  the Icons view shows picture thumbnails (red on screen); Ctrl+O (Open With) on red.png lists Preview, "always" + Enter
  opens it there and makes it the default (~/.config/mimeapps.list); Compress makes docs.zip, Extract unpacks it to
  "docs 2"; Enter on readme.txt opens its default application; `aurora-app open` and xdg-open use the defaults;
no kernel or user fault.
"""
from pathlib import Path
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import nexus_paths  # noqa: E402
import aurora_fixtures as fx  # noqa: E402
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else nexus_paths.runs('files')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else nexus_paths.test_disk()   # a writable copy: staged in place
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
PLACES_WIDTH = 168
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:400]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
SCRIPT = r'''#!/bin/sh
A=/bin/aurora-app; F=/home/nexus/ftest
$A files /home/nexus/trashtest &
while [ ! -e /home/nexus/notes.txt ]; do sleep 1; done
$A files $F
echo "[64] FTEST MIME $(grep image/png /home/nexus/.config/mimeapps.list)"
$A open $F/red.png
xdg-open $F/readme.txt
sleep 5
echo "[64] FTEST DONE"
'''
overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'bin/xdg-open': OUT / 'nexus-installer-ui.elf',
                                    'home/nexus/trashtest/a.txt': b'alpha\n', 'home/nexus/trashtest/b.txt': b'bravo\n',
                                    'home/nexus/ftest/red.png': fx.png(300, 200, (230, 20, 20)), 'home/nexus/ftest/blue.png': fx.png(300, 200, (20, 20, 230)),
                                    'home/nexus/ftest/notes/todo.txt': b'buy milk\nfind the needle in the haystack\n', 'home/nexus/ftest/readme.txt': b'read me\n',
                                    'home/nexus/ftest/sub/deep/needle-name.txt': b'nothing inside\n', 'home/nexus/ftest/docs/a.txt': b'first\n',
                                    'home/nexus/ftest/docs/b/c.txt': b'second\n', 'home/nexus/ftest/test.sh': SCRIPT.encode(),
                                    'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/ftest/test.sh\n'})
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay)
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    w = vm.wait(r'AURORA WINDOW app=nexus.files title=[^\n]* x=(-?\d+) y=(-?\d+)', seconds=60, fail=None); time.sleep(2)
    x0, y0 = int(w.group(1)) + 1 + PLACES_WIDTH, int(w.group(2)) + 28 + 1   # the toolbar's origin (content right of the places sidebar)
    mark = len(vm.text()); vm.tap('delete'); a = seen(vm, r'AURORA FILES TRASH MOVED from=/home/nexus/trashtest/a.txt name=(\S+)', mark, 20)
    time.sleep(.5); mark = len(vm.text()); vm.tap('delete'); b = seen(vm, r'AURORA FILES TRASH MOVED from=/home/nexus/trashtest/b.txt name=(\S+)', mark, 20)
    check('Delete moves the selected files to the Trash', a and b, (a and a.group(0), b and b.group(0)))
    mark = len(vm.text()); vm.goto(x0 + 340, y0 + 22); time.sleep(.3); vm.click()
    o = seen(vm, r'AURORA FILES TRASH OPEN items=(\d+)', mark, 20)
    check('the Trash button shows both items', o and int(o.group(1)) >= 2, o and o.group(0))
    time.sleep(.5); mark = len(vm.text()); vm.tap('ret')
    r = seen(vm, r'AURORA FILES TRASH RESTORED to=(\S+)', mark, 20)
    check('Put Back (Enter) restores a.txt where it was', r and r.group(1) == '/home/nexus/trashtest/a.txt', r and r.group(0))
    time.sleep(.5); mark = len(vm.text()); vm.tap('delete'); time.sleep(.4)
    early = seen(vm, r'AURORA FILES TRASH DELETED', mark, 2); vm.tap('delete')
    d = seen(vm, r'AURORA FILES TRASH DELETED name=b.txt', mark, 20)
    check('Delete pressed twice in the Trash deletes b.txt for good (not after one press)', d and not early, (bool(early), d and d.group(0)))
    vm.shot('files')
    # Notes: Find and Replace All
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('spc'); vm.key('ctrl', False); time.sleep(1.5); vm.type('notes'); time.sleep(1); vm.tap('ret')
    seen(vm, r'AURORA WINDOW app=nexus.notes', mark, 60); time.sleep(2)
    vm.type('one two one three one'); time.sleep(.3)
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('r'); vm.key('ctrl', False); vm.type('one'); vm.tap('ret'); vm.type('four'); vm.tap('ret')
    rep = seen(vm, r'AURORA NOTES REPLACED count=(\d+)', mark, 20)
    check('Notes: Ctrl+R replaces every occurrence (3)', rep and rep.group(1) == '3', rep and rep.group(0))
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('f'); vm.key('ctrl', False); vm.type('three'); vm.tap('ret')
    fnd = seen(vm, r'AURORA NOTES FOUND at=(\d+)', mark, 20)
    check('Notes: Ctrl+F finds the text (wrapping from the cursor)', fnd and fnd.group(1) == '14', fnd and fnd.group(0))
    # ---- round 2: search, thumbnails, Open With + defaults, Compress / Extract
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('s'); vm.key('ctrl', False)
    w2 = seen(vm, r'AURORA FILES FOLDER path=/home/nexus/ftest|AURORA WINDOW app=nexus.files title=[^\n]* x=(-?\d+) y=(-?\d+)', mark, 60); time.sleep(2.5)
    ws = re.findall(r'AURORA WINDOW app=nexus.files title=[^\n]* x=(-?\d+) y=(-?\d+)', vm.text()[mark:])
    fx0, fy0 = (int(ws[-1][0]) + 1 + PLACES_WIDTH, int(ws[-1][1]) + 29) if ws else (x0, y0)
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('f'); vm.key('ctrl', False); time.sleep(.3); vm.type('needle'); vm.tap('ret')
    sr = seen(vm, r'AURORA FILES SEARCH query=needle results=(\d+) content=(\d+) partial=(\d)', mark, 30)
    check('Search: "needle" finds one file by name and one by content', sr and sr.group(1) == '2' and sr.group(2) == '1' and sr.group(3) == '0', sr and sr.group(0))
    vm.shot('search'); vm.tap('backspace'); time.sleep(1)
    mark = len(vm.text()); vm.goto(fx0 + 757, fy0 + 23); time.sleep(.3); vm.click(); vw = seen(vm, r'AURORA FILES VIEW icons', mark, 10); time.sleep(2)
    shot = vm.shot('icons'); reds = 0
    for yy in range(fy0 + 80, fy0 + 500, 3):
        for xx in range(fx0, fx0 + 860, 3):
            p = shot.getpixel((xx, yy)); reds += p[0] > 190 and p[1] < 60 and p[2] < 60
    check('the Icons view shows picture thumbnails', vw and reds > 100, (bool(vw), reds))
    for _ in range(4): vm.tap('right'); time.sleep(.2)   # blue.png docs notes readme.txt red.png sub: the fifth
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('o'); vm.key('ctrl', False)
    ow = seen(vm, r'AURORA FILES OPENWITH type=image/png apps=(\d+)', mark, 10); time.sleep(.5); vm.tap('d'); vm.tap('ret')
    df = seen(vm, r'AURORA FILES DEFAULT type=image/png app=(\S+)', mark, 10); op = seen(vm, r'AURORA FILES OPEN app=(\S+) type=image/png path=/home/nexus/ftest/red.png', mark, 10)
    pv = seen(vm, r'AURORA PREVIEW OPEN path=/home/nexus/ftest/red.png format=PNG', mark, 30)
    check('Open With lists Preview; "always" + Enter opens red.png there and makes it the default', ow and int(ow.group(1)) >= 1 and df and df.group(1) == 'nexus-preview.desktop' and op and pv, (ow and ow.group(0), df and df.group(0), bool(op), bool(pv)))
    time.sleep(2); vm.key('ctrl', True); vm.tap('w'); vm.key('ctrl', False); time.sleep(1.5)
    vm.goto(fx0 + 200, fy0 + 600); vm.click(); time.sleep(.5)   # Files again
    for _ in range(6): vm.tap('left'); time.sleep(.15)
    vm.tap('right'); time.sleep(.3)   # docs
    mark = len(vm.text()); vm.goto(fx0 + 562, fy0 + 23); time.sleep(.3); vm.click()
    cz = seen(vm, r'AURORA FILES COMPRESSED ok=1 path=/home/nexus/ftest/docs.zip files=(\d+)', mark, 20); time.sleep(1)
    for _ in range(2): vm.tap('right'); time.sleep(.2)   # blue.png docs docs.zip
    vm.goto(fx0 + 562, fy0 + 23); time.sleep(.3); vm.click()
    xz = seen(vm, r'AURORA FILES EXTRACTED ok=1 to=/home/nexus/ftest/docs 2 files=(\d+) refused=0', mark, 20)
    check('Compress makes docs.zip (2 files), Extract unpacks it into "docs 2"', cz and cz.group(1) == '2' and xz and xz.group(1) == '2', (cz and cz.group(0), xz and xz.group(0)))
    vm.shot('compressed')
    for _ in range(5): vm.tap('right'); time.sleep(.2)   # blue.png docs "docs 2" docs.zip notes readme.txt: the sixth
    mark = len(vm.text()); vm.tap('ret'); rd = seen(vm, r'AURORA FILES OPEN app=(\S+) type=text/plain path=/home/nexus/ftest/readme.txt', mark, 20)
    check('Enter on readme.txt opens its default application', rd, rd and rd.group(0))
    time.sleep(3); vm.key('ctrl', True); vm.tap('w'); vm.key('ctrl', False); time.sleep(1.5)   # the application
    vm.goto(fx0 + 600, fy0 + 560); vm.click(); time.sleep(.5); vm.key('ctrl', True); vm.tap('w'); vm.key('ctrl', False)   # Files: the script goes on
    mm = seen(vm, r'FTEST MIME ([^\n]*)', 0, 30)
    ao = seen(vm, r'AURORA OPEN type=image/png app=nexus-preview.desktop', 0, 30)
    xo = seen(vm, r'AURORA OPEN type=text/plain app=(\S+)', 0, 30)
    check('mimeapps.list has the choice; `aurora-app open` and xdg-open (a local file) use the defaults', mm and 'nexus-preview.desktop' in mm.group(1) and ao and xo, (mm and mm.group(0), bool(ao), xo and xo.group(0)))
    seen(vm, r'FTEST DONE', 0, 30)
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
