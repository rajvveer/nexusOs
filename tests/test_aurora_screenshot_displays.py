"""Screenshot on several displays, the primary one not at 0,0 (arch/x86_64/aurora_screenshot.c, desk3b), driven like a user.

python -I tests/test_aurora_screenshot_displays.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; a qcow2 overlay holds this tree's desktop.elf and aurora-app) boots with two heads (virtio-vga,
head 1 plugged at 1280x720 over VNC); a script arranges them through the control socket (apply-displays): Virtual-2 at
0,0 left of the primary Virtual-1 at 1280,0, and opens the Calculator. Then:
  Print Screen -> one PNG per display, the primary one first under the usual name (1920x1080), Virtual-2's as " (2)" (1280x720);
  Shift+Print, a 400x300 drag on Virtual-2 (desktop 200,150) -> that display's portion (REGION display=Virtual-2 x=200 y=150);
  Shift+Print, a 400x300 drag on the primary at desktop 1680,300 -> its pixels 400,300 (REGION display=Virtual-1 x=400 y=300);
  the Calculator dragged onto Virtual-2; Shift+Print, Space, click it -> the window saved at its own size (window mode
  hit-tests desktop coordinates on every display);
  no kernel or user fault.
"""
from pathlib import Path
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else Path(r'D:\nexustest\wave3b\ws_desk3b_runs\screenshot_displays')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(r'D:\nexustest\wave3b\ws_desk3b_disk\desktop64.img')
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:400]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


SCRIPT = '''#!/bin/sh
sleep 4
/bin/aurora-app ctl "apply-displays
display Virtual-1 enabled=1 primary=1 x=1280 y=0
display Virtual-2 enabled=1 primary=0 x=0 y=0
end"
echo "[64] SDTEST ARRANGED"
sleep 2
/bin/aurora-app calculator
'''


def region(vm, x0, y0, x1, y1):
    mark = len(vm.text()); vm.key('shift', True); vm.tap('print'); vm.key('shift', False)
    ov = seen(vm, r'AURORA SCREENSHOT OVERLAY mode=region windows=\d+ displays=(\d+)', mark, 30); time.sleep(1.5)
    vm.goto(x0, y0); time.sleep(.4); vm.button('left', True); time.sleep(.2)
    vm.move_to((x0 + x1) // 2, (y0 + y1) // 2); time.sleep(.2); vm.move_to(x1, y1); time.sleep(.3); vm.button('left', False)
    r = seen(vm, r'AURORA SCREENSHOT REGION display=(\S+) x=(\d+) y=(\d+) w=(\d+) h=(\d+)', mark, 30)
    m = seen(vm, r'AURORA SCREENSHOT SAVED region (\d+)x(\d+)', mark, 30)
    return ov, r, m


WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf',
                                    'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/sdtest.sh\n', 'home/nexus/sdtest.sh': SCRIPT.encode()})
vm = desk_vm.DeskVm(WORK, DISK, heads=2, accel=ACCEL, smp=SMP, usb=True, overlay=overlay, plug={1: (1280, 720)})
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    mark = len(vm.text()); arranged = seen(vm, r'SDTEST ARRANGED', 0, 90)
    lay1 = seen(vm, r'AURORA LAYOUT Virtual-1 on 1920x1080@\d+ at 1280,0 size 1920x1080 scale=\d+ primary=1', 0, 30)
    lay2 = seen(vm, r'AURORA LAYOUT Virtual-2 on 1280x720@\d+ at 0,0 size 1280x720 scale=\d+ primary=0', 0, 30)
    check('two displays: Virtual-2 (1280x720) at 0,0, the primary Virtual-1 right of it at 1280,0', arranged and lay1 and lay2, (bool(arranged), bool(lay1), bool(lay2)))
    vm.head0 = (1280, 0, 1920, 1080)   # the USB tablet's head now starts at desktop x 1280
    win = seen(vm, r'AURORA WINDOW app=nexus.calculator title=[^\n]* x=(-?\d+) y=(-?\d+)', 0, 120); time.sleep(3)
    vm.shot('arranged'); vm.shot('arranged-head1', head=1)
    # -- Print Screen: each display
    mark = len(vm.text()); vm.home(1280 + 960, 540); vm.tap('print')
    d1 = seen(vm, r'AURORA SCREENSHOT DISPLAY Virtual-1 x=1280 y=0 1920x1080 primary=1', mark, 60)
    s1 = seen(vm, r'AURORA SCREENSHOT SAVED screen 1920x1080 path=(/home/nexus/Pictures/Screenshot [^\n]*\.png)', mark, 60)
    d2 = seen(vm, r'AURORA SCREENSHOT DISPLAY Virtual-2 x=0 y=0 1280x720 primary=0', mark, 60)
    s2 = seen(vm, r'AURORA SCREENSHOT SAVED screen 1280x720 path=(/home/nexus/Pictures/Screenshot [^\n]* \(2\)\.png)', mark, 60)
    check('Print Screen: one PNG per display, the primary first under the usual name, Virtual-2 as " (2)"',
          d1 and s1 and d2 and s2 and s1.start() < s2.start(), (bool(d1), s1 and s1.group(1), bool(d2), s2 and s2.group(1)))
    time.sleep(2)
    # -- a portion of the display left of the primary one
    ov, r, m = region(vm, 200, 150, 600, 450)
    check('Shift+Print: the overlay covers both displays; a 400x300 drag on Virtual-2 (left of the primary) saves that portion',
          ov and ov.group(1) == '2' and r and r.group(1) == 'Virtual-2' and abs(int(r.group(2)) - 200) <= 3 and abs(int(r.group(3)) - 150) <= 3
          and m and abs(int(m.group(1)) - 400) <= 3 and abs(int(m.group(2)) - 300) <= 3, (ov and ov.group(0), r and r.group(0), m and m.group(0)))
    time.sleep(2)
    # -- a portion of the primary display, which starts at desktop x 1280
    ov, r, m = region(vm, 1280 + 400, 300, 1280 + 800, 600)
    check('Shift+Print: a drag on the offset primary display maps to its own pixels (400,300 400x300)',
          r and r.group(1) == 'Virtual-1' and abs(int(r.group(2)) - 400) <= 3 and abs(int(r.group(3)) - 300) <= 3
          and m and abs(int(m.group(1)) - 400) <= 3 and abs(int(m.group(2)) - 300) <= 3, (r and r.group(0), m and m.group(0)))
    time.sleep(2)
    # -- window mode on Virtual-2
    moved = None
    if win:
        x, y = int(win.group(1)), int(win.group(2))
        mark = len(vm.text()); vm.drag(x + 140, y + 14, 400, 200)
        moved = seen(vm, r'AURORA MOVED app=nexus.calculator x=(-?\d+) y=(-?\d+) screen=Virtual-2', mark, 30)
    saved = None
    if moved:
        nx, ny = int(moved.group(1)), int(moved.group(2)); time.sleep(1.5)
        mark = len(vm.text()); vm.key('shift', True); vm.tap('print'); vm.key('shift', False)
        seen(vm, r'AURORA SCREENSHOT OVERLAY mode=region', mark, 30); time.sleep(1.5); vm.tap('spc'); time.sleep(.5)
        vm.goto(nx + 100, ny + 120); time.sleep(.6); vm.click()
        saved = seen(vm, r'AURORA SCREENSHOT SAVED window (\d+)x(\d+)', mark, 30)
    check('Calculator on Virtual-2: Shift+Print, Space, click saves that window at its own size',
          moved and saved and 150 <= int(saved.group(1)) < 1280 and 150 <= int(saved.group(2)) < 720, (moved and moved.group(0), saved and saved.group(0)))
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
    try: vm.shot('failure')
    except Exception: pass
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
