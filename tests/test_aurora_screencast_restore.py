"""ScreenCast restore tokens (persist_mode 2): xdg-desktop-portal keeps the token, Aurora's backend (nexus_screencast.c)
gives it "restore_data" and shares the same source again without the picker (desk3 round 2).

python -I tests/test_aurora_screencast_restore.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; media_install.py --groups screencast) boots with this tree's Aurora, portal backend and
portal-test (arch/x86_64/portal_test_user.c "screencast-restore"):
  1. ScreenCast with persist_mode 2: Aurora's picker asks, Tab and Enter share the screen; the response carries a restore token;
  2. the same with that token: no picker, the screen is shared at once;
  3. again: persist_mode 2 keeps the permission until revoked (xdg-desktop-portal's permission store), still no picker;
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
WORK = Path(positional[0]) if positional else desk_vm.nexus_paths.runs('screencast_restore')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(desk_vm.nexus_paths.desk_source())
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:600]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


SCRIPT = b'''#!/bin/sh
sleep 25   # the session bus, PipeWire and the portal are started by Aurora
export DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus
/usr/bin/portal-test screencast-restore
echo "[64] SRTEST DONE"
'''
WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'usr/bin/portal-test': OUT / 'portal_test_user.elf',
                                    'usr/libexec/xdg-desktop-portal-aurora': OUT / 'nexus_portal.elf',
                                    'usr/share/xdg-desktop-portal/portals/aurora.portal': (PORTAL / 'aurora.portal').read_bytes().replace(b'\r\n', b'\n'),
                                    'usr/share/xdg-desktop-portal/nexusos-portals.conf': (PORTAL / 'nexusos-portals.conf').read_bytes().replace(b'\r\n', b'\n'),
                                    'usr/share/dbus-1/services/org.freedesktop.impl.portal.desktop.aurora.service': (PORTAL / 'org.freedesktop.impl.portal.desktop.aurora.service').read_bytes().replace(b'\r\n', b'\n'),
                                    'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/srtest.sh\n', 'home/nexus/srtest.sh': SCRIPT})
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay)
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    p1 = vm.wait(r'AURORA SHARE PICKER items=(\d+) screens=(\d+)', seconds=180, fail=None); time.sleep(1.5); vm.tap('tab'); time.sleep(.3); vm.tap('ret')   # from Cancel to Share
    first = seen(vm, r'PT SCREENCAST FIRST ok=(\d) streams=(\d+) token=(\S+)', 0, 60)
    check('persist_mode 2: the picker asks, the screen is shared, a restore token comes back', p1 and first and first.group(1) == '1' and first.group(2) == '1' and first.group(3) != '-', (bool(p1), first and first.group(0)))
    mark = first.end() if first else 0   # (seen from 0: absolute)
    restored = seen(vm, r'PT SCREENCAST RESTORED ok=(\d) streams=(\d+) ms=(\d+)', mark, 60)
    end = mark + restored.end() if restored else len(vm.text())
    between = re.findall(r'AURORA SHARE PICKER items=', vm.text()[mark:end])
    check('with the token: no picker, the same screen at once', restored and restored.group(1) == '1' and restored.group(2) == '1' and not between and int(restored.group(3)) < 10000,
          (restored and restored.group(0), len(between)))
    reused = seen(vm, r'PT SCREENCAST REUSED ok=(\d) streams=(\d+)', end, 60)
    later = re.findall(r'AURORA SHARE PICKER items=', vm.text()[end:])
    check('persist_mode 2 keeps the permission: a third request with the token is shared again without asking', reused and reused.group(1) == '1' and not later, (reused and reused.group(0), len(later)))
    seen(vm, r'SRTEST DONE', 0, 30)
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
