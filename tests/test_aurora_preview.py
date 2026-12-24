"""Preview (arch/x86_64/aurora_preview.c): PDF documents, driven like a user, plus hostile files.

python -I tests/test_aurora_preview.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; needs media_install.py --groups documents; a qcow2 overlay holds this tree's desktop.elf,
aurora-app and the files of tests/aurora_fixtures.py) runs a script that opens Preview several times:
  1. a 3-page PDF opens with its size and page count and shows page 1 (red); Right goes to page 2 (blue); a click on the
     third small page goes to page 3 (green); + zooms in and 0 fits the width again; R turns the pages; Ctrl+C copies the
     page's text; Ctrl+P says that printing needs CUPS (none on the FAT32 desktop); F fills the screen, Esc leaves it;
  2. random bytes, a broken PDF, an empty file, a folder and a missing file each give a reason;
no kernel or user fault.
"""
from pathlib import Path
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import aurora_fixtures as fx  # noqa: E402
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else desk_vm.nexus_paths.runs('preview')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(desk_vm.nexus_paths.desk_source())
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


def count_color(shot, box, rgb, tolerance=40):
    x0, y0, x1, y1 = box; n = 0
    for y in range(max(0, y0), min(shot.height, y1), 4):
        for x in range(max(0, x0), min(shot.width, x1), 4):
            p = shot.getpixel((x, y))
            if all(abs(p[i] - rgb[i]) <= tolerance for i in range(3)): n += 1
    return n


SCRIPT = r'''#!/bin/sh
export AURORA_UI_TRACE=1; A=/bin/aurora-app; P=/home/nexus/docs
$A preview $P/doc.pdf
echo "[64] PVTEST PHASE1 DONE"
for f in garbage.pdf bad.pdf empty.pdf folder.pdf missing.pdf; do $A preview $P/bad/$f; echo "[64] PVTEST CLOSED $f"; done
echo "[64] PVTEST PHASE2 DONE"
'''
RED, GREEN, BLUE = (255, 0, 0), (0, 153, 51), (0, 0, 255)
WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
files = {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf',
         'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/docs/test.sh\n', 'home/nexus/docs/test.sh': SCRIPT.encode(),
         'home/nexus/docs/doc.pdf': fx.pdf([(1, 0, 0), (0, 0, 1), (0, 0.6, 0.2)]),
         'home/nexus/docs/bad/garbage.pdf': bytes(range(256)) * 20, 'home/nexus/docs/bad/empty.pdf': b'', 'home/nexus/docs/bad/folder.pdf/x': b'x',
         'home/nexus/docs/bad/bad.pdf': b'%PDF-1.4\n1 0 obj << /Type /Catalog /Pages 9 0 R >> endobj\ntrailer << /Root 1 0 R >>\n%%EOF\n'}
overlay_stage.stage(DISK, overlay, files)
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay)
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    app = 'nexus.preview'
    w = vm.wait(r'AURORA WINDOW app=nexus.preview title=[^\n]* x=(-?\d+) y=(-?\d+)', seconds=60, fail=None)
    wx, wy = (int(w.group(1)), int(w.group(2))) if w else (480, 190); box = (wx + 175, wy + 60, wx + 890, wy + 750)   # right of the small pages
    p = seen(vm, r'AURORA PREVIEW OPEN path=/home/nexus/docs/doc.pdf format=PDF size=(\d+)x(\d+) pages=(\d+)', 0, 60)
    seen(vm, r'AURORA PREVIEW PAGE 1 of 3 rendered=', 0, 30); time.sleep(1); shot = vm.shot('page1'); n = count_color(shot, box, RED, 50)
    check('the PDF opens (595x842, 3 pages) and page 1 is red', p and p.group(1) == '595' and p.group(3) == '3' and n > 1000, (p and p.group(0), n))
    mark = len(vm.text()); vm.tap('right'); g = seen(vm, r'AURORA PREVIEW PAGE 2 of 3 rendered=', 0, 30); time.sleep(1); n = count_color(vm.shot('page2'), box, BLUE, 50)
    check('Right shows page 2 (blue)', g and n > 1000, (bool(g), n))
    thumbs = [c for c in vm.controls(app) if c[0] == 'button' and c[4] == 'Page 3']
    vm.press(app, 'Page 3'); g = seen(vm, r'AURORA PREVIEW PAGE 3 of 3 rendered=', 0, 30); time.sleep(1); n = count_color(vm.shot('page3'), box, GREEN, 50)
    check('a click on the third small page shows page 3 (green)', g and n > 1000, (thumbs, bool(g), n))
    mark = len(vm.text()); vm.tap('equal'); z = seen(vm, r'AURORA PREVIEW ZOOM percent=(\d+)', mark, 10); mark = len(vm.text()); vm.tap('0'); z0 = seen(vm, r'AURORA PREVIEW ZOOM percent=(\d+)', mark, 10)
    check('+ zooms in, 0 fits the width again', z and z0 and int(z.group(1)) > int(z0.group(1)) * 1.2, (z and z.group(0), z0 and z0.group(0)))
    mark = len(vm.text()); vm.tap('r'); r = seen(vm, r'AURORA PREVIEW ROTATED angle=90', mark, 10); time.sleep(1.5); vm.shot('turned')
    vm.key('shift', True); vm.tap('r'); vm.key('shift', False); back = seen(vm, r'AURORA PREVIEW ROTATED angle=0', mark, 10)
    check('R turns the pages right, Shift+R back', r and back, (bool(r), bool(back)))
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('c'); vm.key('ctrl', False); c = seen(vm, r'AURORA PREVIEW COPIED bytes=(\d+)', mark, 15)
    check('Ctrl+C copies the text of the page', c and int(c.group(1)) >= 6, c and c.group(0))
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('p'); vm.key('ctrl', False); pr = seen(vm, r'AURORA PREVIEW PRINT (\S+)', mark, 20)
    check('Ctrl+P: printing needs CUPS here (FAT32 desktop, no lp)', pr and pr.group(1) == 'unavailable', pr and pr.group(0))
    vm.tap('home'); time.sleep(1); vm.tap('f'); time.sleep(1.5); full = count_color(vm.shot('fullscreen'), (0, 0, 1920, 1080), RED, 50); vm.tap('esc'); time.sleep(1); small = count_color(vm.shot('window'), (wx + 905, 0, 1920, 1080), RED, 50)
    check('F fills the screen, Esc leaves it', full > 20000 and small == 0, (full, small))
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('w'); vm.key('ctrl', False); seen(vm, r'PVTEST PHASE1 DONE', mark, 30)
    why = {}
    for name in ('garbage.pdf', 'bad.pdf', 'empty.pdf', 'folder.pdf', 'missing.pdf'):
        m = seen(vm, r'AURORA PREVIEW ERROR path=/home/nexus/docs/bad/%s why=([^\n]+)' % re.escape(name), 0, 40); why[name] = m and m.group(1); time.sleep(.8); vm.shot(name.replace('.', '-'))
        vm.key('ctrl', True); vm.tap('w'); vm.key('ctrl', False); seen(vm, r'PVTEST CLOSED ' + re.escape(name), 0, 20)
    check('random bytes, a broken PDF, an empty file, a folder and a missing file each give a reason', all(why.values()), why)
    done = seen(vm, r'PVTEST PHASE2 DONE', 0, 30)
    log = vm.text()
    check('no kernel or user fault (Preview survived every file)', done and 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
