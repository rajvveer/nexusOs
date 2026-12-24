"""Preview (arch/x86_64/aurora_preview.c, aurora_image.c): pictures and PDF documents, driven like a user, plus hostile files.

python -I tests/test_aurora_preview.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; needs media_install.py --groups documents for PDF; a qcow2 overlay holds this tree's
desktop.elf/aurora-app and the files of tests/aurora_fixtures.py) runs a script that opens Preview twice:
  1. red.png (alpha), a progressive JPEG, an animated GIF, a BMP, a WebP and a 2-page PDF: each opens with its format
     and size and shows its colour on screen; Ctrl+E exports the PNG as a PDF; Right goes through files and pages (PDF
     page 1 red, page 2 blue, rendered by poppler); + zooms, 0 fits, R rotates (the size turns); Ctrl+P says printing
     needs CUPS (none on the FAT32 desktop);
  2. hostile files (a truncated PNG, a PNG claiming 100000x100000 pixels, random bytes as .jpg, an empty file, a broken
     PDF) each give a reason, and the PDF exported in 1 opens as a 1-page red document;
no kernel or user fault.
"""
from pathlib import Path
import re
import struct
import sys
import time
import zlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import nexus_paths  # noqa: E402
import aurora_fixtures as fx  # noqa: E402
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else nexus_paths.runs('preview')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else nexus_paths.test_disk()   # a writable copy: staged in place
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


def huge_png():
    ihdr = struct.pack('>IIBBBBB', 100000, 100000, 8, 2, 0, 0, 0)
    def chunk(tag, data): return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data))
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) + chunk(b'IDAT', zlib.compress(b'\0' * 1000)) + chunk(b'IEND', b'')


SCRIPT = r'''#!/bin/sh
A=/bin/aurora-app; P=/home/nexus/pics
$A preview $P/red.png $P/photo.jpg $P/anim.gif $P/pic.bmp $P/pic.webp $P/doc.pdf
echo "[64] PVTEST PHASE1 DONE"
$A preview $P/bad/truncated.png $P/bad/huge.png $P/bad/garbage.jpg $P/bad/empty.png $P/bad/bad.pdf $P/red.pdf
echo "[64] PVTEST PHASE2 DONE $(ls -l $P/red.pdf | tr -s ' ' | cut -d' ' -f5)"
'''
RED, GREEN, BLUE, ORANGE, PURPLE = (220, 30, 30), (30, 160, 40), (20, 40, 220), (200, 120, 0), (120, 0, 160)
WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
truncated = fx.png(640, 480, RED)
files = {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf',
         'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/pics/test.sh\n', 'home/nexus/pics/test.sh': SCRIPT.encode(),
         'home/nexus/pics/red.png': fx.png(640, 480, RED, alpha=255), 'home/nexus/pics/photo.jpg': fx.picture('JPEG', 800, 600, GREEN, progressive=True, quality=90),
         'home/nexus/pics/anim.gif': fx.gif(400, 300, [BLUE, (250, 220, 0)]), 'home/nexus/pics/pic.bmp': fx.picture('BMP', 500, 400, ORANGE),
         'home/nexus/pics/pic.webp': fx.picture('WEBP', 600, 450, PURPLE, quality=90), 'home/nexus/pics/doc.pdf': fx.pdf([(1, 0, 0), (0, 0, 1)]),
         'home/nexus/pics/bad/truncated.png': truncated[:len(truncated) // 3], 'home/nexus/pics/bad/huge.png': huge_png(),
         'home/nexus/pics/bad/garbage.jpg': b'\xff\xd8\xff' + bytes(range(256)) * 20, 'home/nexus/pics/bad/empty.png': b'',
         'home/nexus/pics/bad/bad.pdf': b'%PDF-1.4\n1 0 obj << /Type /Catalog /Pages 9 0 R >> endobj\ntrailer << /Root 1 0 R >>\n%%EOF\n'}
overlay_stage.stage(DISK, overlay, files)
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay)
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    w = vm.wait(r'AURORA WINDOW app=nexus.preview title=[^\n]* x=(-?\d+) y=(-?\d+)', seconds=60, fail=None); time.sleep(2)
    wx, wy = (int(w.group(1)), int(w.group(2))) if w else (480, 190)
    box = (wx, wy + 72, wx + 960, wy + 680)
    log = vm.text()
    o = re.search(r'AURORA PREVIEW OPEN path=/home/nexus/pics/red.png format=PNG size=640x480', log)
    shot = vm.shot('png'); check('PNG with alpha opens at 640x480 and shows red', o and count_color(shot, box, RED) > 400, (bool(o), count_color(shot, box, RED)))
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('e'); vm.key('ctrl', False)
    ex = seen(vm, r'AURORA PREVIEW EXPORTED path=(\S+)', mark, 20)
    check('Ctrl+E exports the picture as red.pdf', ex and ex.group(1) == '/home/nexus/pics/red.pdf', ex and ex.group(0))
    expected = [('photo.jpg', 'JPEG', '800x600', GREEN), ('anim.gif', 'GIF', '400x300', BLUE), ('pic.bmp', 'BMP', '500x400', ORANGE), ('pic.webp', 'WebP', '600x450', PURPLE)]
    for name, fmt, size, color in expected:
        mark = len(vm.text()); vm.tap('right')
        m = seen(vm, r'AURORA PREVIEW OPEN path=/home/nexus/pics/%s format=(\S+) size=(\d+x\d+)' % re.escape(name), mark, 30); time.sleep(1.5)
        shot = vm.shot(name.replace('.', '-'))
        check('%s opens (%s %s) and shows its colour' % (name, fmt, size), m and m.group(1) == fmt and m.group(2) == size and count_color(shot, box, color) > 300, (m and m.group(0), count_color(shot, box, color)))
    mark = len(vm.text()); vm.tap('r'); r = seen(vm, r'AURORA PREVIEW ROTATED angle=90 size=450x600', mark, 15)
    check('R rotates the picture (600x450 -> 450x600)', r, r and r.group(0))
    mark = len(vm.text()); vm.tap('right')
    p = seen(vm, r'AURORA PREVIEW OPEN path=/home/nexus/pics/doc.pdf format=PDF size=(\d+)x(\d+) pages=(\d+)', mark, 60); time.sleep(2)
    shot = vm.shot('pdf-page1')
    check('the PDF opens with 2 pages and page 1 is red (poppler)', p and p.group(3) == '2' and count_color(shot, box, (255, 0, 0), 50) > 400, (p and p.group(0), count_color(shot, box, (255, 0, 0), 50)))
    mark = len(vm.text()); vm.tap('right'); g = seen(vm, r'AURORA PREVIEW PAGE 2 of 2 rendered=(\d+)x(\d+)', mark, 60); time.sleep(2)
    shot = vm.shot('pdf-page2')
    check('Right shows page 2 (blue)', g and count_color(shot, box, (0, 0, 255), 50) > 400, (g and g.group(0), count_color(shot, box, (0, 0, 255), 50)))
    mark = len(vm.text()); vm.tap('kp_add'); z = seen(vm, r'AURORA PREVIEW ZOOM percent=(\d+)', mark, 30)
    vm.tap('0'); z0 = seen(vm, r'AURORA PREVIEW ZOOM percent=(\d+)', mark + 1 if z else mark, 30)
    check('+ zooms in, 0 fits again', z and int(z.group(1)) > 100, (z and z.group(0), z0 and z0.group(0)))
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('p'); vm.key('ctrl', False)
    pr = seen(vm, r'AURORA PREVIEW PRINT (\S+)', mark, 20)
    check('Ctrl+P: printing needs CUPS here (FAT32 desktop, no lp)', pr and pr.group(1) == 'unavailable', pr and pr.group(0))
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('w'); vm.key('ctrl', False)
    seen(vm, r'PVTEST PHASE1 DONE', mark, 30)
    w2 = vm.wait(r'AURORA WINDOW app=nexus.preview title=[^\n]* x=(-?\d+) y=(-?\d+)', mark, 60, fail=None); time.sleep(2)
    for _ in range(5): vm.tap('right'); time.sleep(2.5)
    d = seen(vm, r'PVTEST PHASE1 DONE', 0, 1)
    log = vm.text()[mark:]
    errors = dict(re.findall(r'AURORA PREVIEW ERROR path=/home/nexus/pics/bad/(\S+) why=([^\n]*)', log))
    check('hostile files: truncated, oversized, garbage, empty and broken PDF each give a reason', all(k in errors for k in ('truncated.png', 'huge.png', 'garbage.jpg', 'empty.png', 'bad.pdf')), errors)
    rp = re.search(r'AURORA PREVIEW OPEN path=/home/nexus/pics/red.pdf format=PDF size=(\d+)x(\d+) pages=1', log)
    shot = vm.shot('exported-pdf')
    check('the exported PDF opens as one red page', rp and count_color(shot, box, RED, 50) > 300, (rp and rp.group(0), count_color(shot, box, RED, 50)))
    vm.key('ctrl', True); vm.tap('w'); vm.key('ctrl', False); done = seen(vm, r'PVTEST PHASE2 DONE (\d+)', 0, 30)
    log = vm.text()
    check('no kernel or user fault (Preview survived every file)', done and 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
