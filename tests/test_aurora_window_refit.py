"""A new window that grows after its first map stays inside the work area (arch/x86_64/desktop.c fit_until, desk3b; app3b's
firefox-esr case: its CSD buffer, wider than the screen, came after the first configure and ran off the right edge).

python -I tests/test_aurora_window_refit.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; a qcow2 overlay holds this tree's desktop.elf, aurora-app and /bin/growtest = grow_user.c)
boots; the desktop runs growtest: a 480x320 window, 1.5 s later 2100x700 (wider than the 1920-pixel work area). Checks:
Aurora places it, then refits it (AURORA WINDOW REFIT: x >= 0 and x + width <= the work area, or a configure to the work
area that the client follows); no kernel or user fault.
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
WORK = Path(positional[0]) if positional else Path(r'D:\nexustest\wave3b\ws_desk3b_runs\window_refit')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(r'D:\nexustest\wave3b\ws_desk3b_disk\desktop64.img')
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:400]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'bin/growtest': OUT / 'grow_user.elf',
                                    'nexus/desktop.args': b'--aurora\n/bin/sh\n-c\nsleep 4; /bin/growtest 2100 700\n'})
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay)
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    placed = seen(vm, r'AURORA WINDOW app=nexus.growtest title=[^\n]* x=(-?\d+) y=(-?\d+)', 0, 60)
    grown = seen(vm, r'GROWTEST grown (\d+)x(\d+)', 0, 30)
    refit = seen(vm, r'AURORA WINDOW REFIT app=nexus.growtest x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+) area=(\d+)x(\d+)', 0, 20)
    check('the window is placed, then grows to 2100x700', placed and grown, (placed and placed.group(0), grown and grown.group(0)))
    fits = False
    if refit:
        x, w, aw = int(refit.group(1)), int(refit.group(3)), int(refit.group(5))
        fits = x >= 0 and (x + w <= aw or w > aw)
    configure = seen(vm, r'GROWTEST configure (\d+)x(\d+)', 0, 10)
    check('Aurora refits it into the work area (moved left; wider than the area: configured to the area and followed)',
          refit and fits and (int(refit.group(3)) <= int(refit.group(5)) or (configure and int(configure.group(1)) <= int(refit.group(5)))),
          (refit and refit.group(0), configure and configure.group(0)))
    time.sleep(2); vm.shot('refit')
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
