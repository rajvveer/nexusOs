"""RemoteDesktop round 2 (desk3b): ConnectToEIS (libei/libeis), the touchscreen, keysyms through the active (non-US)
layout, absolute motion on a window stream, and the menu-bar indicator of an input-only session - through
xdg-desktop-portal and Aurora's backend (nexus_screencast.c).

python -I tests/test_aurora_remotedesktop2.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; media_install.py --groups screencast,remotedesktop) boots with this tree's Aurora, portal
backend, touch-test (arch/x86_64/touch_user.c) and eis-test (arch/x86_64/eis_test_user.c) and a virtio-multitouch-pci
device; the script switches Aurora to the German layout first.
  notify: devices 7 (keyboard|pointer|touchscreen) + a window stream (the picker's first window: touch-test).
    - NotifyPointerMotionAbsolute on the window stream + a click: touch-test gets the button at (120,90) of its surface;
    - NotifyTouchDown/Up on the window stream: touch-test gets wl_touch down at (200,150) and up; bad slots are refused;
    - keysyms "z" "y" "@" EuroSign udiaeresis typed into Notes with the German keymap (z on KEY_Y, @ and the euro
      sign with AltGr) and saved: the file holds "zy@" + euro sign + u-umlaut;
  eis: an input-only session (no screen): Aurora's orange remote-control indicator appears (the purple screen-sharing
    one does not); ConnectToEIS gives libei pointer, absolute pointer (region = the display), keyboard (Aurora's XKB
    keymap) and touch devices; Notify* calls are refused meanwhile; the absolute pointer clicks the dock's Calculator,
    the relative pointer drags its window by (+300,+150), the keyboard types "eis" into Notes (+ Ctrl+S), a touch
    lands on touch-test; a click on the indicator ends the session (libei sees the disconnect, the indicator goes);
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
PORTAL = ROOT / 'arch/x86_64/portal'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else desk_vm.nexus_paths.runs('remotedesktop2')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(desk_vm.nexus_paths.desk_source())
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:700]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


def after(vm, pattern, mark, seconds):
    m = seen(vm, pattern, mark, seconds)
    return (m, mark + m.end()) if m else (None, mark)


SCRIPT = b'''#!/bin/sh
sleep 25   # the session bus, PipeWire and the portal are started by Aurora
export DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus
/bin/aurora-app ctl set-keyboard layouts=de
/bin/touch-test touch 900 &
sleep 4
/usr/bin/eis-test notify
echo "[64] RD2 FILE $(cat /home/nexus/rd2.txt)"
/usr/bin/eis-test eis
echo "[64] RD2 EIS FILE $(cat /home/nexus/eis.txt)"
echo "[64] RD2 DONE"
'''
WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'usr/bin/eis-test': OUT / 'eis_test_user.elf',
                                    'bin/touch-test': OUT / 'touch_user.elf', 'usr/libexec/xdg-desktop-portal-aurora': OUT / 'nexus_portal.elf',
                                    'usr/share/xdg-desktop-portal/portals/aurora.portal': (PORTAL / 'aurora.portal').read_bytes().replace(b'\r\n', b'\n'),
                                    'usr/share/xdg-desktop-portal/nexusos-portals.conf': (PORTAL / 'nexusos-portals.conf').read_bytes().replace(b'\r\n', b'\n'),
                                    'usr/share/dbus-1/services/org.freedesktop.impl.portal.desktop.aurora.service': (PORTAL / 'org.freedesktop.impl.portal.desktop.aurora.service').read_bytes().replace(b'\r\n', b'\n'),
                                    'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/rd2.sh\n', 'home/nexus/rd2.sh': SCRIPT})
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay, extra=('-device', 'virtio-multitouch-pci'))
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    tw, mark = after(vm, r'AURORA WINDOW app=nexus\.touchtest title=[^\n]* x=(-?\d+) y=(-?\d+)', 0, 120)
    ox, oy = (int(tw.group(1)) + 1, int(tw.group(2)) + 1) if tw else (0, 0)
    # ---- notify
    p1, mark = after(vm, r'AURORA SHARE PICKER items=(\d+) [^\n]*remote=1', mark, 120); time.sleep(1.5)
    if p1: vm.shot('picker-notify')
    vm.tap('tab'); time.sleep(.3); vm.tap('ret')   # from Cancel to Allow
    started, mark = after(vm, r'ET NOTIFY STARTED ok=(\d) devices=(\d+) streams=(\d+) node=(\d+)', mark, 60)
    check('RemoteDesktop with a touchscreen + a window stream: devices 7, one stream', started and started.group(1) == '1' and started.group(2) == '7' and started.group(3) == '1', started and started.group(0))
    pt, _ = after(vm, r'ET NOTIFY WINDOW POINTER ok=(\d)', mark, 20)
    log = vm.text()[mark:]
    btn = re.search(r'TOUCHTEST button 272 pressed', log); where = re.findall(r'TOUCHTEST (?:enter|pmotion) x=(-?\d+) y=(-?\d+)', log[:log.find('button 272 pressed')] if btn else log)
    check('absolute motion on a window stream + a click reach the window at (120,90) of the stream', pt and pt.group(1) == '1' and btn and where and abs(int(where[-1][0]) - 120) <= 2 and abs(int(where[-1][1]) - 90) <= 2,
          (pt and pt.group(0), bool(btn), where[-3:]))
    tc, mark2 = after(vm, r'ET NOTIFY TOUCH ok=(\d) up=(\d)', mark, 20)
    log = vm.text()[mark:mark2 + 2000]
    down = re.search(r'TOUCHTEST down id=\d+ x=(-?\d+) y=(-?\d+)', log)
    hostile = seen(vm, r'RemoteDesktop \S+: touch refused \(up of a slot that is not down\)', mark, 10)   # the frontend answers Notify* at once: the backend logs the refusal
    check('NotifyTouchDown/Up on the window stream: wl_touch down at (200,150) + up; a bad slot is refused',
          tc and tc.group(1) == '1' and tc.group(2) == '1' and down and abs(int(down.group(1)) - 200) <= 2 and abs(int(down.group(2)) - 150) <= 2 and 'TOUCHTEST up id=' in log and hostile and not re.search(r'touch 12 down', vm.text()[mark:]),   # slot 12: refused by the frontend or the backend
          (tc and tc.group(0), down and down.group(0), hostile and hostile.group(0)))
    content, mark = after(vm, r'RD2 FILE ([^\r\n]*)', mark2, 120)
    want = 'zy@\u20ac\u00fc'.encode('utf-8').decode('latin1')
    zkey = re.search(r'keysym 0x7a -> key 21 pressed \(active keymap\)', vm.text())
    euro = re.search(r'keysym 0x20ac -> key 18\+altgr pressed \(active keymap\)', vm.text())
    vm.shot('typed-de')
    check('keysyms through the active German keymap: "z" on KEY_Y, "@"/euro with AltGr, u-umlaut: the file holds zy@\u20ac\u00fc',
          content and content.group(1).strip() == want and zkey and euro, (content and content.group(1), bool(zkey), bool(euro)))
    # ---- eis (input only)
    p2, mark = after(vm, r'AURORA SHARE PICKER items=(\d+) [^\n]*remote=1', mark, 120); time.sleep(1.5)
    if p2: vm.shot('picker-eis')
    vm.tap('tab'); time.sleep(.3); vm.tap('ret')
    started, mark = after(vm, r'ET EIS STARTED ok=(\d) devices=(\d+) streams=(\d+)', mark, 60)
    indicator = seen(vm, r'AURORA REMOTE CONTROL on devices=(\d+)', mark - 3000 if mark > 3000 else 0, 20)
    position = seen(vm, r'AURORA REMOTE CONTROL indicator x=(\d+) cy=(\d+)', mark - 3000 if mark > 3000 else 0, 20)
    sharing = re.search(r'AURORA SCREEN SHARING on', vm.text()[mark - 3000 if mark > 3000 else 0:])
    check('an input-only session: devices 7, no stream; Aurora\'s remote-control indicator appears (no screen-sharing one)',
          started and started.group(1) == '1' and started.group(2) == '7' and started.group(3) == '0' and indicator and position and not sharing,
          (started and started.group(0), indicator and indicator.group(0), position and position.group(0), bool(sharing)))
    ready, mark3 = after(vm, r'ET EIS READY pointer=(\d) absolute=(\d) keyboard=(\d) touch=(\d)', mark, 60)
    log = vm.text()[mark:mark3]
    keymap = re.search(r'ET EIS DEVICE keyboard "[^"]*" keymap=xkb size=(\d+)', log); region = re.search(r'ET EIS DEVICE absolute "[^"]*" region=(\d+)x(\d+)\+0\+0', log)
    refused = seen(vm, r'ET EIS NOTIFY-AFTER-EIS (\S+)', mark, 5)
    check('ConnectToEIS: libei gets pointer, absolute pointer (region = the display), keyboard (Aurora\'s XKB keymap) and touch; Notify* refused meanwhile',
          ready and ready.groups() == ('1', '1', '1', '1') and keymap and int(keymap.group(1)) > 1000 and region and refused and refused.group(1) == 'PASS',
          (ready and ready.group(0), keymap and keymap.group(0), region and region.group(0), refused and refused.group(0)))
    win, mark4 = after(vm, r'AURORA WINDOW app=nexus\.calculator title=[^\n]* x=(-?\d+) y=(-?\d+)', mark3, 40)
    moved, mark5 = after(vm, r'AURORA MOVED app=nexus\.calculator x=(-?\d+) y=(-?\d+)', mark4, 40)
    dx = int(moved.group(1)) - int(win.group(1)) if moved and win else None; dy = int(moved.group(2)) - int(win.group(2)) if moved and win else None
    check('EIS absolute pointer + button open the dock\'s Calculator; the relative pointer drags it by (+300,+150)', win and moved and abs(dx - 300) <= 2 and abs(dy - 150) <= 2, (win and win.group(0), moved and moved.group(0), dx, dy))
    saved, mark6 = after(vm, r'AURORA NOTES SAVED bytes=3 path=/home/nexus/eis\.txt', mark5, 60)
    touched, mark7 = after(vm, r'ET EIS TOUCHED at=(\d+),(\d+) window=(-?\d+),(-?\d+)', mark3, 60)   # first, while touch-test is the only window
    tdown = re.search(r'TOUCHTEST down id=\d+ x=(-?\d+) y=(-?\d+)', vm.text()[mark3:mark4] if touched else '')
    ex, ey = (int(touched.group(1)) - ox, int(touched.group(2)) - oy) if touched else (0, 0)
    check('EIS keyboard types into Notes (saved); an EIS touch lands on touch-test at its point',
          saved and touched and tdown and abs(int(tdown.group(1)) - ex) <= 3 and abs(int(tdown.group(2)) - ey) <= 3, (bool(saved), touched and touched.group(0), tdown and tdown.group(0), ex, ey))
    wait_stop, mark8 = after(vm, r'ET EIS WAITING STOP', mark5, 60)
    position = None
    for m in re.finditer(r'AURORA REMOTE CONTROL indicator x=(\d+) cy=(\d+)', vm.text()): position = m
    if position:
        x, cy = int(position.group(1)) + 15, int(position.group(2))
        # a tap on the touchscreen (the QMP pointer buttons may go to the multitouch device): Aurora's pointer emulation clicks it
        rx, ry = round(x * 32767 / 1919), round(cy * 32767 / 1079)
        vm.q.cmd('input-send-event', {'events': [{'type': 'mtt', 'data': {'type': 'begin', 'slot': 0, 'tracking-id': 77, 'axis': 'x', 'value': 0}},
                                                 {'type': 'mtt', 'data': {'type': 'data', 'slot': 0, 'tracking-id': 77, 'axis': 'x', 'value': rx}},
                                                 {'type': 'mtt', 'data': {'type': 'data', 'slot': 0, 'tracking-id': 77, 'axis': 'y', 'value': ry}}]}); time.sleep(.1)
        vm.q.cmd('input-send-event', {'events': [{'type': 'mtt', 'data': {'type': 'end', 'slot': 0, 'tracking-id': -1, 'axis': 'x', 'value': 0}}]}); time.sleep(.5)
    stopped = seen(vm, r'AURORA REMOTE CONTROL STOPPED BY USER devices=(\d+)', mark8, 20)
    closed = seen(vm, r'RemoteDesktop \S+: stopped from Aurora\'s menu bar', mark8, 20)
    gone = seen(vm, r'ET EIS END disconnected=1', mark8, 60); off = seen(vm, r'AURORA REMOTE CONTROL off', mark8, 30)
    eisfile = seen(vm, r'RD2 EIS FILE ([^\r\n]*)', mark8, 60)
    vm.shot('stopped')
    check('a click on the indicator stops the session: libei sees the disconnect, the indicator goes; Notes saved "eis"',
          position and stopped and closed and gone and off and eisfile and eisfile.group(1).strip() == 'eis',
          (position and position.group(0), stopped and stopped.group(0), bool(closed), bool(gone), bool(off), eisfile and eisfile.group(1)))
    seen(vm, r'RD2 DONE', 0, 30)
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
