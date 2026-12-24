"""Touch input end to end (desk3b): QEMU's virtio-multitouch-pci -> the kernel's virtio-input driver (virtio_input.c,
an evdev multitouch node) -> Aurora (aurora_touch.c) -> wl_touch clients, pointer emulation and gestures.

python -I tests/test_aurora_touch.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only) boots through a qcow2 overlay with out/desktop.elf, out/aurora_app.elf and
out/touch_user.elf (/bin/touch-test) and a virtio-multitouch-pci device; touches are injected with QMP input-send-event
"mtt" events (protocol B: slot, tracking id, x/y in 0..32767 of the first display). Checks:
  - the kernel finds the touchscreen, Aurora opens it and announces wl_seat's touch capability;
  - a wl_touch client (touch-test touch): a tap is down + up + frame at the right surface-local point, a drag sends
    motion, two fingers are two ids, a third finger cancels the sequence (wl_touch.cancel) and the three-finger swipe
    left switches to workspace 2 (swipe right back);
  - a client without wl_touch (touch-test pointer): a tap is a left click at the finger, a drag is press + motion +
    release, a two-finger swipe is finger-source scrolling (axis + axis_stop);
  - no kernel or user fault.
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
WORK = Path(positional[0]) if positional else Path(r'D:\nexustest\wave3b\ws_desk3b_runs\touch')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(r'D:\nexustest\wave3b\ws_desk3b_disk\desktop64.img')
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:600]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


SCRIPT = r'''#!/bin/sh
/bin/touch-test touch 300
/bin/touch-test pointer 300
echo "[64] TOUCHSCRIPT DONE"
'''
WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'bin/touch-test': OUT / 'touch_user.elf',
                                    'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/touch.sh\n', 'home/nexus/touch.sh': SCRIPT.encode()})
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay, extra=('-device', 'virtio-multitouch-pci'))
W, H = 1920, 1080


def raw(x, y): return round(x * 32767 / (W - 1)), round(y * 32767 / (H - 1))


def mtt(*events):
    """events: (kind, slot, tid, x, y) with kind begin|update|end; x/y desktop pixels (ignored for end)."""
    out = []
    for kind, slot, tid, x, y in events:
        out.append({'type': 'mtt', 'data': {'type': kind, 'slot': slot, 'tracking-id': -1 if kind == 'end' else tid, 'axis': 'x', 'value': 0}})   # QEMU sends the id as ABS_MT_TRACKING_ID: -1 lifts
        if kind != 'end':
            rx, ry = raw(x, y)
            out.append({'type': 'mtt', 'data': {'type': 'data', 'slot': slot, 'tracking-id': tid, 'axis': 'x', 'value': rx}})
            out.append({'type': 'mtt', 'data': {'type': 'data', 'slot': slot, 'tracking-id': tid, 'axis': 'y', 'value': ry}})
    vm.q.cmd('input-send-event', {'events': out}); time.sleep(.08)


def lines(pattern, mark): return re.findall(pattern, vm.text()[mark:])


try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    out = seen(vm, r'AURORA OUTPUT \S+ on (\d+)x(\d+)@', 0, 5)
    if out: W, H = int(out.group(1)), int(out.group(2))
    kernel = seen(vm, r'\[64\] VIRTIO INPUT ([^\n]*) event(\d+) touchscreen (msix|polled)', 0, 5)
    aurora = seen(vm, r'AURORA TOUCH device event(\d+) "[^"]*" multitouch x=0\.\.(\d+) y=0\.\.(\d+)', 0, 30)
    check('kernel virtio-input touchscreen node + Aurora opens it (multitouch, 0..32767)', kernel and aurora and aurora.group(2) == '32767', (kernel and kernel.group(0), aurora and aurora.group(0)))
    w = seen(vm, r'AURORA WINDOW app=nexus\.touchtest title=[^\n]* x=(-?\d+) y=(-?\d+)', 0, 60)
    ready = seen(vm, r'TOUCHTEST ready mode=touch touch=(\d)', 0, 30)
    caps = seen(vm, r'TOUCHTEST caps=(\d+)', 0, 5)
    check('wl_seat announces touch and the client gets a wl_touch', ready and ready.group(1) == '1' and caps and int(caps.group(1)) & 4, (ready and ready.group(0), caps and caps.group(0)))
    ox, oy = (int(w.group(1)) + 1, int(w.group(2)) + 1) if w else (760, 362)   # a Wayland toplevel's surface (the title bar is above it)
    time.sleep(2)
    # tap
    mark = len(vm.text()); x, y = ox + 100, oy + 80
    mtt(('begin', 0, 1, x, y)); mtt(('end', 0, 1, 0, 0)); time.sleep(1)
    down = seen(vm, r'TOUCHTEST down id=(\d+) x=(-?\d+) y=(-?\d+)', mark, 10); up = seen(vm, r'TOUCHTEST up id=(\d+)', mark, 10)
    check('a tap: wl_touch down at the surface point + up + frame', down and up and abs(int(down.group(2)) - 100) <= 2 and abs(int(down.group(3)) - 80) <= 2 and down.group(1) == up.group(1) and lines(r'TOUCHTEST frame', mark),
          (down and down.group(0), up and up.group(0)))
    # drag
    mark = len(vm.text()); mtt(('begin', 0, 2, ox + 50, oy + 150))
    for step in range(1, 6): mtt(('update', 0, 2, ox + 50 + step * 30, oy + 150))
    mtt(('end', 0, 2, 0, 0)); time.sleep(1)
    motion = [int(m) for m in lines(r'TOUCHTEST motion id=\d+ x=(-?\d+) y=-?\d+', mark)]
    check('a drag: motion events moving right, then up', len(motion) >= 4 and motion == sorted(motion) and motion[-1] >= 190 and lines(r'TOUCHTEST up id=', mark), motion)
    # two fingers: two ids
    mark = len(vm.text()); mtt(('begin', 0, 3, ox + 100, oy + 100), ('begin', 1, 4, ox + 200, oy + 100)); time.sleep(.3)
    mtt(('end', 0, 3, 0, 0), ('end', 1, 4, 0, 0)); time.sleep(1)
    ids = set(lines(r'TOUCHTEST down id=(\d+)', mark))
    check('two fingers: two touch points with their own ids', len(ids) == 2 and len(lines(r'TOUCHTEST up id=', mark)) == 2, ids)
    # three fingers: cancel + workspace gesture
    mark = len(vm.text()); base = [(ox + 150, oy + 150), (ox + 200, oy + 160), (ox + 250, oy + 150)]
    for i, (bx, by) in enumerate(base): mtt(('begin', i, 10 + i, bx, by))   # one finger after the other: the client gets two, then the cancel
    for step in range(1, 7): mtt(*[('update', i, 10 + i, bx - step * 40, by) for i, (bx, by) in enumerate(base)])
    mtt(*[('end', i, 10 + i, 0, 0) for i in range(3)]); time.sleep(1.5)
    cancel = lines(r'TOUCHTEST cancel', mark); gesture = seen(vm, r'AURORA TOUCH GESTURE swipe-left fingers=3 [^\n]*workspace=(\d+)', mark, 10)
    check('a third finger cancels the client\'s sequence; the three-finger swipe left switches to the next workspace', cancel and gesture and gesture.group(1) == '1', (cancel, gesture and gesture.group(0)))
    time.sleep(1); vm.shot('workspace2')
    mark = len(vm.text()); base = [(ox + 50, oy + 150), (ox + 100, oy + 160), (ox + 150, oy + 150)]
    mtt(*[('begin', i, 20 + i, bx, by) for i, (bx, by) in enumerate(base)])
    for step in range(1, 7): mtt(*[('update', i, 20 + i, bx + step * 40, by) for i, (bx, by) in enumerate(base)])
    mtt(*[('end', i, 20 + i, 0, 0) for i in range(3)]); time.sleep(1.5)
    back = seen(vm, r'AURORA TOUCH GESTURE swipe-right fingers=3 [^\n]*workspace=(\d+)', mark, 10)
    check('swipe right: back to the first workspace', back and back.group(1) == '0', back and back.group(0))
    # the pointer client (no wl_touch): a tap in the touch client's corner ends it, the script starts the pointer client
    mark = len(vm.text()); mtt(('begin', 0, 29, ox + 4, oy + 4)); mtt(('end', 0, 29, 0, 0))
    check('the touch client quits on its corner tap', seen(vm, r'TOUCHTEST quit', mark, 15), vm.text()[mark:][-500:])
    pw = seen(vm, r'AURORA WINDOW app=nexus\.pointertest title=[^\n]* x=(-?\d+) y=(-?\d+)', mark, 200)
    pready = seen(vm, r'TOUCHTEST ready mode=pointer touch=0', mark, 30)
    if pw and pready:
        px, py = int(pw.group(1)) + 1, int(pw.group(2)) + 1; time.sleep(2)
        mark = len(vm.text()); mtt(('begin', 0, 30, px + 120, py + 90)); mtt(('end', 0, 30, 0, 0)); time.sleep(1)
        press = seen(vm, r'TOUCHTEST button 272 pressed', mark, 10); release = seen(vm, r'TOUCHTEST button 272 released', mark, 10)
        where = lines(r'TOUCHTEST (?:enter|pmotion) x=(-?\d+) y=(-?\d+)', mark)
        check('no wl_touch: a tap is a left click at the finger', press and release and where and abs(int(where[-1][0]) - 120) <= 2 and abs(int(where[-1][1]) - 90) <= 2, (bool(press), bool(release), where[-3:]))
        mark = len(vm.text()); mtt(('begin', 0, 31, px + 60, py + 200))
        for step in range(1, 6): mtt(('update', 0, 31, px + 60 + step * 25, py + 200))
        mtt(('end', 0, 31, 0, 0)); time.sleep(1)
        log = vm.text()[mark:]
        drag = log.find('button 272 pressed') >= 0 and log.find('button 272 released') > log.find('button 272 pressed') and len(re.findall(r'TOUCHTEST pmotion', log)) >= 3
        check('no wl_touch: a drag is press + motion + release', drag, log[-1500:])
        mark = len(vm.text()); mtt(('begin', 0, 32, px + 150, py + 200), ('begin', 1, 33, px + 200, py + 200))
        for step in range(1, 6): mtt(('update', 0, 32, px + 150, py + 200 - step * 20), ('update', 1, 33, px + 200, py + 200 - step * 20))
        mtt(('end', 0, 32, 0, 0), ('end', 1, 33, 0, 0)); time.sleep(1)
        axes = lines(r'TOUCHTEST axis vertical (-?[\d.]+)', mark)
        check('no wl_touch: a two-finger swipe scrolls (finger source, axis_stop at the end), no click',
              len(axes) >= 3 and all(float(a) > 0 for a in axes) and lines(r'TOUCHTEST axis-source 1', mark) and lines(r'TOUCHTEST axis-stop', mark) and not lines(r'button 272 pressed', mark), axes)
    else: check('the pointer test window appeared', False, 'no pointer window')
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
