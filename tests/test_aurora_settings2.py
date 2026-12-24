"""System Settings round 2 (desk3): Date & Time (aurora_settings_datetime.c + the desktop's aurora_datetime.c and the kernel's
FAT32 desktop-owner clock rule), Default Apps, Login Items (aurora_autostart.c) and Storage, driven like a user.

python -I tests/test_aurora_settings2.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N] [--ntp-port 9243]

The desktop disk (read only; tzdata from media_install.py --groups datetime) boots a script that opens Settings pages
one after another; this test runs a small SNTP server on the host (QEMU user networking: 10.0.2.2:PORT) that answers
2031-03-04 05:06:07 UTC:
  Date & Time: typing "Kolkata" filters the zones, Enter uses Asia/Kolkata (the desktop's TZ); the server field takes
  10.0.2.2:PORT, the switch turns automatic time on and the clock jumps to 2031 (SNTP, clock_settime by the desktop
  user - allowed on FAT32 roots only);
  Default Apps: clicking "Pictures" and "Web browser" writes ~/.config/mimeapps.list;
  Login Items: "Add: Notes" writes ~/.config/autostart/nexus-notes.desktop;
  Storage: the volumes and the home folder's categories (Pictures holds the staged 2 MB file);
then a second boot (same overlay) starts Notes by itself (XDG autostart) and keeps the time zone; no fault.
"""
from pathlib import Path
import calendar
import re
import socket
import struct
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import nexus_paths  # noqa: E402
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp', '--ntp-port'))]
WORK = Path(positional[0]) if positional else nexus_paths.runs('settings2')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else nexus_paths.test_disk()   # a writable copy: staged in place
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
NTP_PORT = int(argv[argv.index('--ntp-port') + 1]) if '--ntp-port' in argv else 9243
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
FAKE = calendar.timegm((2031, 3, 4, 5, 6, 7, 0, 0, 0))
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


def sntp_server(stop):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(('127.0.0.1', NTP_PORT)); s.settimeout(0.5)
    while not stop.is_set():
        try: data, peer = s.recvfrom(512)
        except socket.timeout: continue
        if len(data) < 48: continue
        now = FAKE + (time.time() % 1); secs = int(now) + 2208988800; frac = int((now % 1) * 2**32)
        reply = bytes([0x24, 2, 6, 0xEC]) + b'\0' * 8 + b'NXTS' + struct.pack('>II', secs, frac) + data[40:48] + struct.pack('>II', secs, frac) * 2
        s.sendto(reply, peer); print('  [sntp] answered', peer, flush=True)
    s.close()


SCRIPT = r'''#!/bin/sh
A=/bin/aurora-app
if [ -e /home/nexus/.settings2-done ]; then echo "[64] S2TEST SECOND BOOT zone=$(cat /home/nexus/.aurora/timezone)"; exec sleep 3600; fi
$A settings datetime
echo "[64] S2TEST YEAR $(date -u +%Y)"
$A settings defaults
echo "[64] S2TEST MIME $(grep -c = /home/nexus/.config/mimeapps.list) $(grep image/png /home/nexus/.config/mimeapps.list)"
$A settings startup
echo "[64] S2TEST AUTOSTART $(cat /home/nexus/.config/autostart/nexus-notes.desktop | tr '\n' ' ')"
$A settings storage
touch /home/nexus/.settings2-done
echo "[64] S2TEST DONE"
'''
WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf',
                                    'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/s2test.sh\n', 'home/nexus/s2test.sh': SCRIPT.encode(),
                                    'home/nexus/Pictures/big.bin': b'\x5a' * (2 << 20)})
stop = threading.Event(); server = threading.Thread(target=sntp_server, args=(stop,), daemon=True); server.start()


def window(vm, mark):
    w = vm.wait(r'AURORA WINDOW app=nexus.settings title=[^\n]* x=(-?\d+) y=(-?\d+)', mark, 60, fail=None); time.sleep(2)
    return (int(w.group(1)), int(w.group(2))) if w else (512, 204)


def close(vm, wx, wy): vm.goto(wx + 15, wy + 14); time.sleep(.3); vm.click(); time.sleep(1)


vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay, keep_overlay=True)
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    wx, wy = window(vm, 0); px, py = wx + 1 + 201, wy + 29
    en = seen(vm, r'AURORA SETTINGS DATETIME zones=(\d+) mode=(\S+) zone=(\S+) ntp=(\d)', 0, 20)
    mark = len(vm.text()); vm.goto(px + 220, py + 260); time.sleep(.3); vm.click(); vm.type('Kolkata'); time.sleep(.5); vm.shot('zones'); vm.tap('ret')
    z = seen(vm, r'AURORA DATETIME ZONE Asia/Kolkata', mark, 20)
    check('Date & Time: tzdata zones listed, "Kolkata" + Enter makes Asia/Kolkata the zone (desktop TZ)', en and int(en.group(1)) > 300 and en.group(2) == 'desktop' and z, (en and en.group(0), bool(z)))
    mark = len(vm.text()); vm.goto(px + 260, py + 160); time.sleep(.3); vm.click()
    for _ in range(24): vm.tap('backspace')
    vm.type('10.0.2.2:%d' % NTP_PORT); vm.tap('ret'); time.sleep(1)
    vm.goto(px + 580, py + 130); time.sleep(.3); vm.click()
    on = seen(vm, r'AURORA DATETIME NTP on server=10.0.2.2:%d' % NTP_PORT, mark, 20)
    sy = seen(vm, r'AURORA DATETIME NTP synced server=10.0.2.2:%d offset=([-\d.]+)' % NTP_PORT, mark, 40); time.sleep(2); vm.shot('datetime')
    check('automatic time from 10.0.2.2: SNTP steps the clock by years (the desktop owner may, FAT32)', on and sy and float(sy.group(1)) > 1e8, (bool(on), sy and sy.group(0)))
    mark = len(vm.text()); close(vm, wx, wy)
    yr = seen(vm, r'S2TEST YEAR (\d+)', mark, 30)
    check('the system clock now says 2031', yr and yr.group(1) == '2031', yr and yr.group(0))
    wx, wy = window(vm, mark); px, py = wx + 1 + 201, wy + 29
    mark = len(vm.text()); vm.goto(px + 200, py + 137); time.sleep(.3); vm.click(); time.sleep(.5); vm.goto(px + 200, py + 97); time.sleep(.3); vm.click(); time.sleep(.5)
    d1 = seen(vm, r'AURORA SETTINGS DEFAULT kind=Pictures app=(\S+) ok=1', mark, 10); d2 = seen(vm, r'AURORA SETTINGS DEFAULT kind=Web browser app=(\S+) ok=(\d)', mark, 5)
    vm.shot('defaults'); close(vm, wx, wy)
    mm = seen(vm, r'S2TEST MIME (\d+) ([^\n]*)', mark, 30)
    check('Default Apps: Pictures (and the web browser when one is installed) written to mimeapps.list', d1 and mm and 'image/png=' in mm.group(2) and int(mm.group(1)) >= 5, (d1 and d1.group(0), d2 and d2.group(0), mm and mm.group(0)))
    wx, wy = window(vm, mark); px, py = wx + 1 + 201, wy + 29
    mark = len(vm.text()); vm.goto(px + 462, py + 148); time.sleep(.3); vm.click()
    ad = seen(vm, r'AURORA SETTINGS LOGIN added nexus-notes.desktop exec=/bin/aurora-app notes ok=1', mark, 10); vm.shot('login'); close(vm, wx, wy)
    au = seen(vm, r'S2TEST AUTOSTART ([^\n]*)', mark, 30)
    check('Login Items: "Add: Notes" writes ~/.config/autostart/nexus-notes.desktop', ad and au and 'Exec=/bin/aurora-app notes' in au.group(1) and 'Hidden=false' in au.group(1), (bool(ad), au and au.group(0)))
    wx, wy = window(vm, mark)
    st = seen(vm, r'AURORA SETTINGS STORAGE volumes=(\d+)', mark, 20); hm = seen(vm, r'AURORA SETTINGS STORAGE home Documents=(\d+) Downloads=\d+ Pictures=(\d+)', mark, 60)
    time.sleep(1); vm.shot('storage'); close(vm, wx, wy)
    check('Storage: the volumes and the home folder by kind (Pictures >= 2 MB)', st and int(st.group(1)) >= 1 and hm and int(hm.group(2)) >= 2 << 20, (st and st.group(0), hm and hm.group(0)))
    seen(vm, r'S2TEST DONE', mark, 30)
    log1 = vm.text()
    vm.close()
    vm = desk_vm.DeskVm(WORK / 'boot2', DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay, keep_overlay=True)
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    dt = seen(vm, r'AURORA DATETIME zone=(\S+) ntp=(\d) server=(\S+)', 0, 30)
    a2 = seen(vm, r'AURORA AUTOSTART name=nexus-notes.desktop pid=(\d+)', 0, 30)
    nw = seen(vm, r'AURORA WINDOW app=nexus.notes', 0, 60)
    check('second boot: Notes starts by itself (XDG autostart), the zone and automatic time are kept', dt and dt.group(1) == 'Asia/Kolkata' and dt.group(2) == '1' and a2 and nw, (dt and dt.group(0), a2 and a2.group(0), bool(nw)))
    time.sleep(2); vm.shot('autostart')
    log = log1 + vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    stop.set(); vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
