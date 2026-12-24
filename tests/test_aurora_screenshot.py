"""Screenshot and Activity Monitor on Aurora (arch/x86_64/aurora_screenshot.c, aurora_activity.c), driven like a user.

python -I tests/test_aurora_screenshot.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; a qcow2 overlay holds this tree's desktop.elf and aurora-app; the desktop's application is
/usr/bin/sleep 900, a process to force quit) boots, then:
  Print Screen -> the whole screen saved as a PNG in ~/Pictures (1920x1080);
  Shift+Print, drag 400x300 on the frozen screen -> that portion saved (400x300);
  Spotlight "activity" -> Activity Monitor lists the processes and samples CPU/memory/disk/network;
  Shift+Print, Space, click the Activity Monitor window -> that window's own pixels saved at its size;
  (Shift+Super+1..4 stay the window manager's "move the window to workspace N", test_aurora_wm.py)
  in Activity Monitor: type "sleep", Delete twice -> SIGKILL, the process exits;
  Ctrl+Print -> the screen copied to the clipboard as image/png;
  Shift+Super+5 -> the Screenshot panel, "Record Entire Screen" -> an animated PNG until the menu-bar screen-sharing
  indicator (found on screen by its colour) is clicked;
  no kernel or user fault.
"""
from pathlib import Path
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import nexus_paths  # noqa: E402
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else nexus_paths.runs('screenshot')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else nexus_paths.test_disk()   # a writable copy: staged in place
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
overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'nexus/desktop.args': b'--aurora\n/usr/bin/sleep\n900\n'})
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay)
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300); time.sleep(4)
    mark = len(vm.text()); vm.tap('print')
    m = seen(vm, r'AURORA SCREENSHOT SAVED screen (\d+)x(\d+) path=([^\n]*)', mark, 60)
    check('Print Screen saves the whole screen in ~/Pictures', m and (m.group(1), m.group(2)) == ('1920', '1080') and m.group(3).startswith('/home/nexus/Pictures/Screenshot '), m and m.group(0))
    mark = len(vm.text()); vm.key('shift', True); vm.tap('print'); vm.key('shift', False)
    ov = seen(vm, r'AURORA SCREENSHOT OVERLAY mode=region', mark, 30); time.sleep(1.5)
    vm.goto(400, 300); time.sleep(.3); vm.button('left', True); time.sleep(.2); vm.goto(600, 450); time.sleep(.2); vm.goto(800, 600); time.sleep(.3); vm.button('left', False)
    m = seen(vm, r'AURORA SCREENSHOT SAVED region (\d+)x(\d+)', mark, 30)
    check('Shift+Print: a dragged portion of the frozen screen is saved (400x300)', ov and m and abs(int(m.group(1)) - 400) <= 3 and abs(int(m.group(2)) - 300) <= 3, m and m.group(0))
    time.sleep(1); mark = len(vm.text()); vm.key('ctrl', True); vm.tap('spc'); vm.key('ctrl', False); time.sleep(1.5); vm.type('activity'); time.sleep(1); vm.tap('ret')
    w = seen(vm, r'AURORA WINDOW app=nexus.activity title=Activity Monitor x=(-?\d+) y=(-?\d+)', mark, 60)
    a = seen(vm, r'AURORA ACTIVITY processes=(\d+) cpu=(\d+) mem_used_mb=(\d+)', mark, 60)
    check('Activity Monitor opens from Spotlight and lists the processes', w and a and int(a.group(1)) >= 5 and int(a.group(3)) > 0, a and a.group(0))
    time.sleep(3); vm.shot('activity')
    if w:
        wx, wy = int(w.group(1)), int(w.group(2))
        mark = len(vm.text()); vm.key('shift', True); vm.tap('print'); vm.key('shift', False)
        seen(vm, r'AURORA SCREENSHOT OVERLAY', mark, 30); time.sleep(1.5); vm.tap('spc'); time.sleep(.5)
        vm.goto(wx + 300, wy + 200); time.sleep(.6); vm.click()
        m = seen(vm, r'AURORA SCREENSHOT SAVED window (\d+)x(\d+)', mark, 30)
        check('Shift+Print, Space, click: the window is saved at its own size', m and int(m.group(1)) >= 600 and int(m.group(2)) >= 400 and (m.group(1), m.group(2)) != ('1920', '1080'), m and m.group(0))
        time.sleep(1.5); vm.goto(wx + 300, wy + 200); time.sleep(.3); vm.click(); time.sleep(.5)   # focus Activity Monitor again
        mark = len(vm.text()); vm.type('sleep'); time.sleep(.5); vm.tap('delete'); time.sleep(.4); vm.tap('delete')
        k = seen(vm, r'AURORA ACTIVITY FORCEQUIT pid=(\d+) name=sleep result=ok', mark, 20)
        gone = k and seen(vm, r'AURORA CHILD EXIT pid=%s status=' % k.group(1), mark, 20)
        check('Activity Monitor: type-ahead "sleep", Delete twice force quits it (the process exits)', k and gone, k and k.group(0))
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('print'); vm.key('ctrl', False)
    m = seen(vm, r'AURORA SCREENSHOT CLIPBOARD image/png (\d+)x(\d+) bytes=(\d+)', mark, 60)
    check('Ctrl+Print copies the screen to the clipboard as image/png', m and (m.group(1), m.group(2)) == ('1920', '1080') and int(m.group(3)) > 10000, m and m.group(0))
    time.sleep(2.5)
    mark = len(vm.text()); vm.key('shift', True); vm.key('meta_l', True); vm.tap('5'); vm.key('meta_l', False); vm.key('shift', False)
    p = seen(vm, r'AURORA SCREENSHOT PANEL', mark, 30); time.sleep(2)
    for _ in range(3): vm.tap('down'); time.sleep(.2)
    vm.tap('ret')
    r = seen(vm, r'AURORA SCREENSHOT RECORDING (\d+)x(\d+)', mark, 30)
    on = seen(vm, r'AURORA SCREEN SHARING on', mark, 20); time.sleep(3)
    shot = vm.shot('recording'); spot = None
    for x in range(1100, 1919, 2):   # the indicator: a purple square in the menu bar
        for y in range(4, 24, 2):
            px = shot.getpixel((x, y))
            if abs(px[0] - 0x8E) < 20 and abs(px[1] - 0x44) < 20 and abs(px[2] - 0xEC) < 20: spot = (x, y); break
        if spot: break
    check('Shift+Super+5 -> Record Entire Screen starts a recording and the menu-bar indicator shows', p and r and on and spot, (bool(p), bool(r), bool(on), spot))
    if spot:
        mark2 = len(vm.text()); vm.goto(spot[0] + 4, 14); time.sleep(.3); vm.click()
        d = seen(vm, r'AURORA SCREENSHOT RECORDED frames=(\d+) seconds=([\d.]+) stopped=(\S+) path=([^\n]*)', mark2, 30)
        check('clicking the indicator stops it: an animated PNG of >= 10 frames in ~/Pictures', d and int(d.group(1)) >= 10 and d.group(3) == 'indicator' and d.group(4).endswith('.apng'), d and d.group(0))
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
