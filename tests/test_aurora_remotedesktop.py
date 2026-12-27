"""RemoteDesktop portal (desk3 round 2): xdg-desktop-portal's RemoteDesktop through Aurora's backend (nexus_screencast.c):
keyboard + pointer injected by a /dev/uinput device after the user allows it, the screen shared on the same session,
restore tokens, and calls that must be refused.

python -I tests/test_aurora_remotedesktop.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; media_install.py --groups screencast) boots with this tree's Aurora, portal backend and
portal-test (arch/x86_64/portal_test_user.c "remotedesktop"):
  1. RemoteDesktop.CreateSession + SelectDevices (keyboard|pointer, persist_mode 2) + ScreenCast.SelectSources (monitor) +
     RemoteDesktop.Start: Aurora's picker asks "Allow Remote Control" (Tab, Enter allows): devices 3, one stream, a token;
  2. NotifyPointerMotionAbsolute on that stream + NotifyPointerButton click the dock's Calculator: it opens;
  3. a press on its title bar, NotifyPointerMotion x10, release: Aurora moves the window by exactly (+300,+150);
  4. Notes on an empty file, NotifyKeyboardKeycode "remote" + NotifyKeyboardKeysym "OK!" (Shift added for the keysyms)
     + Ctrl+S: the file holds "remoteOK!";
  5. hostile: a Notify call straight to the backend (not from the frontend's connection) is refused; a keycode out of
     range, a non-button, an unknown stream, a NaN/huge motion and a keysym not on the layout are refused, the portal lives;
  6. the restore token: the same devices and screen again without the picker;
  7. Shift left pressed when that session closes is released by the backend;
  8. the consent dialog alone, for a request nobody wants, while Notes has the keyboard: Enter pressed 12 times while it
     opens and once more later (Cancel has the focus) allows nothing. It comes last, because steps 2 and 3 count on the
     places that Aurora gives to the first windows;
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
WORK = Path(positional[0]) if positional else desk_vm.nexus_paths.runs('remotedesktop')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(desk_vm.nexus_paths.desk_source())
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:600]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


def after(vm, pattern, mark, seconds):
    """The match of pattern at or after the absolute offset mark, with absolute offsets (vm.wait's are relative)."""
    m = seen(vm, pattern, mark, seconds)
    return (m, mark + m.end()) if m else (None, mark)


SCRIPT = b'''#!/bin/sh
sleep 25   # the session bus, PipeWire and the portal are started by Aurora
export DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus
: > /home/nexus/rdtest.txt
/usr/bin/portal-test remotedesktop
echo "[64] RDTEST FILE $(cat /home/nexus/rdtest.txt)"
# the consent dialog alone, for a request the user does not want: the host presses Enter as somebody who types in Notes does
AURORA_DIALOG_FD=3 AURORA_DIALOG_ITEMS="$(printf 'input devices\tKeyboard and pointer')" AURORA_DIALOG_REMOTE='your keyboard and pointer' AURORA_DIALOG_APP=test.unwanted \
    /bin/aurora-app screenshare 3>/home/nexus/rdchoice.txt
echo "[64] RDTEST UNWANTED status=$? choice=$(cat /home/nexus/rdchoice.txt)."
echo "[64] RDTEST DONE"
'''
WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'usr/bin/portal-test': OUT / 'portal_test_user.elf',
                                    'usr/libexec/xdg-desktop-portal-aurora': OUT / 'nexus_portal.elf',
                                    'usr/share/xdg-desktop-portal/portals/aurora.portal': (PORTAL / 'aurora.portal').read_bytes().replace(b'\r\n', b'\n'),
                                    'usr/share/xdg-desktop-portal/nexusos-portals.conf': (PORTAL / 'nexusos-portals.conf').read_bytes().replace(b'\r\n', b'\n'),
                                    'usr/share/dbus-1/services/org.freedesktop.impl.portal.desktop.aurora.service': (PORTAL / 'org.freedesktop.impl.portal.desktop.aurora.service').read_bytes().replace(b'\r\n', b'\n'),
                                    'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/rdtest.sh\n', 'home/nexus/rdtest.sh': SCRIPT})
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay)
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    p1, mark = after(vm, r'AURORA SHARE PICKER items=(\d+) screens=(\d+) app=[^\n]* remote=1', 0, 180); time.sleep(1.5)
    if p1: vm.shot('picker')
    vm.tap('tab'); time.sleep(.3); vm.tap('ret')   # from Cancel to Allow
    started, mark = after(vm, r'PT RD STARTED ok=(\d) devices=(\d+) streams=(\d+) node=(\d+) token=(\S+)', mark, 60)
    check('RemoteDesktop + screen: the picker asks to allow remote control; devices 3, one stream, a restore token',
          p1 and started and started.group(1) == '1' and started.group(2) == '3' and started.group(3) == '1' and started.group(5) != '-', (p1 and p1.group(0), started and started.group(0)))
    win, mark2 = after(vm, r'AURORA WINDOW app=nexus.calculator title=[^\n]* x=(-?\d+) y=(-?\d+)', mark, 30)
    pointed = seen(vm, r'RemoteDesktop \S+: pointer to 1120,1040 ', mark, 5)   # desk3b: "... (desktop) from stream N"
    check('absolute motion on the screen stream + a click open the dock\'s Calculator', win and pointed, (win and win.group(0), bool(pointed)))
    moved, mark3 = after(vm, r'AURORA MOVED app=nexus.calculator x=(-?\d+) y=(-?\d+)', mark2, 30)
    dx = int(moved.group(1)) - int(win.group(1)) if moved and win else None; dy = int(moved.group(2)) - int(win.group(2)) if moved and win else None
    vm.shot('dragged')
    check('a press on the title bar + relative motion move the window by (+300,+150)', moved and dx is not None and abs(dx - 300) <= 2 and abs(dy - 150) <= 2, (moved and moved.group(0), dx, dy))
    saved, mark4 = after(vm, r'AURORA NOTES SAVED bytes=9 path=/home/nexus/rdtest.txt', mark3, 60)
    content = seen(vm, r'RDTEST FILE ([^\r\n]*)', mark4, 90)
    vm.shot('typed')
    check('keycodes + keysyms (Shift added) type into Notes and Ctrl+S saves "remoteOK!"', saved and content and content.group(1).strip() == 'remoteOK!',
          (saved and saved.group(0), content and content.group(1)))
    log = vm.text()
    hostile = re.search(r'PT RD HOSTILE direct-to-backend (\S+)', log)
    refused = [w for w in ('keycode refused', 'keysym 0x20ac refused', 'not the session\'s portal') if not re.search(r'AURORA SCREENCAST (?:RemoteDesktop|session) \S+: [^\n]*' + re.escape(w), log)]   # desk3b: the keysym is logged
    check('hostile: a call straight to the backend and out-of-range values are refused; the portal keeps running',
          hostile and hostile.group(1) == 'PASS' and not refused and 'PT RD HOSTILE DONE' in log, (hostile and hostile.group(0), refused))
    restored, mark5 = after(vm, r'PT RD RESTORED ok=(\d) devices=(\d+) streams=(\d+) ms=(\d+)', mark3, 60)
    between = re.findall(r'AURORA SHARE PICKER items=', vm.text()[mark2:mark5]) if restored else ['?']
    check('the restore token: the same devices and screen again without the picker', restored and restored.group(1) == '1' and restored.group(2) == '3' and restored.group(3) == '1' and not between,
          (restored and restored.group(0), len(between)))
    released = seen(vm, r'RemoteDesktop \S+: input device removed \((\d+) keys released\)', mark5, 20)
    check('a key left down when the session closes is released by the backend', released and released.group(1) == '1', released and released.group(0))
    asked, mark6 = after(vm, r'AURORA SHARE PICKER items=1 screens=1 app=test\.unwanted remote=1', mark5, 60)
    for _ in range(12): vm.tap('ret'); time.sleep(.2)   # typing goes on while the dialog opens: none of these allows it
    time.sleep(1.2); vm.shot('unwanted'); vm.tap('ret')
    unwanted, end = after(vm, r'RDTEST UNWANTED status=(\d+) choice=([^\n]*)\.', mark6, 60)
    check('Enter in the untouched consent dialog, at once and later, allows nothing', asked and unwanted and unwanted.groups() == ('1', '') and 'AURORA SHARE PICKER SHARE' not in vm.text()[mark6:end], unwanted and unwanted.group(0))
    seen(vm, r'RDTEST DONE', 0, 30)
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
