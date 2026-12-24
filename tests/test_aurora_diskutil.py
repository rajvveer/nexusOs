"""Disk Utility (arch/x86_64/aurora_diskutil.c) through the root disk service nexus-diskd (desk3b) on the FAT32 desktop
with a USB stick, driven like a user.

python -I tests/test_aurora_diskutil.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; needs media_install.py --groups disktools) boots with a blank 128 MiB USB stick (a qcow2
in WORK), /usr/libexec/{nexus-diskd,nexus-polkitd,nexus-auth} (Aurora's root phase starts the service and the broker)
and an administrator account nexus with a password (autologin, so no greeter). The helper refuses bad device names and
missing disks on the command line; then in the window:
  the list shows the system disk (marked) and the stick; Erase on the whole stick asks for an administrator (the Aurora
  authentication dialog, polkit modify-device): Esc refuses it (nothing changes), the password lets the service make a
  GPT with one partition and format it as exFAT "TESTVOL"; the new volume is mounted without a password (the active
  session's filesystem-mount); Unmount, First Aid (fsck.exfat; the authorization is kept 5 minutes), Mount
  (/media/nexus/TESTVOL) work; Erase the partition as ext4 and Mount it (fuse2fs as root, nosuid,nodev); a name with "/"
  is refused; Encrypt makes a LUKS2 volume with FAT32 inside, mounted; Lock closes it; Erase on the system disk is
  refused; Erase the whole stick as FAT32, then Eject: the stick leaves the list; no kernel or user fault.
"""
from pathlib import Path
import re
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402
from sha512_crypt import sha512_crypt  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
QEMU_IMG = r'C:\Program Files\qemu\qemu-img.exe'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else Path(r'D:\nexustest\wave3b\ws_desk3b_runs\diskutil')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(r'D:\nexustest\wave3b\ws_desk3b_disk\desktop64.img')
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
PASSWORD = 'diskAdmin7'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


SCRIPT = r'''#!/bin/sh
A=/bin/aurora-app
$A diskutil-helper format /dev/../etc/passwd fat32 X
$A diskutil-helper check /dev/nosuchdisk
$A diskutil
echo "[64] DUTEST DONE"
'''
ETC = {'etc/passwd': b'root:x:0:0:root:/root:/bin/bash\nnexus:x:1000:1000:nexus:/home/nexus:/bin/bash\n',
       'etc/group': b'root:x:0:\ntty:x:5:\ndisk:x:6:\nsudo:x:27:nexus\nnexus:x:1000:\n',
       'etc/shadow': ('root:!:20000:0:99999:7:::\nnexus:%s:20000:0:99999:7:::\n' % sha512_crypt(PASSWORD, 'DiskUtilSalt1234')).encode(),
       'home/nexus/.aurora/login.conf': b'autologin=1\nlock_after=0\nlock_on_sleep=0\n'}
WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
stick = stage_dir / 'stick.qcow2'; stick.unlink(missing_ok=True)   # (DeskVm clears WORK's *.qcow2)
subprocess.run([QEMU_IMG, 'create', '-q', '-f', 'qcow2', str(stick), '128M'], check=True)
files = {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'usr/libexec/nexus-diskd': OUT / 'nexus-diskd.elf',
         'usr/libexec/nexus-polkitd': OUT / 'nexus-polkitd.elf', 'usr/libexec/nexus-auth': OUT / 'nexus-auth.elf',
         'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/dutest.sh\n', 'home/nexus/dutest.sh': SCRIPT.encode()}
files.update(ETC)
overlay_stage.stage(DISK, overlay, files)
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay,
                    extra=('-drive', f'if=none,id=stick,file={stick},format=qcow2', '-device', 'usb-storage,bus=xhci.0,drive=stick,removable=on'))


def listing(after):
    m = None
    for m in re.finditer(r'AURORA DISKUTIL LIST count=(\d+)([^\n]*)', vm.text()[after:]): pass
    return [tuple(e.split(':')) for e in m.group(2).split()] if m else []


def select(name, cx, cy, after=0):
    names = [e[0] for e in listing(after)]
    if name not in names: return False
    vm.goto(cx + 120, cy + 30 + names.index(name) * 30 + 14); time.sleep(.3); vm.click(); time.sleep(.5); return True


def button(i, cx, cy): vm.goto(cx + 270 + i * 108 + 50, cy + 85); time.sleep(.3); vm.click(); time.sleep(.6)


def erase(fmt_steps, label, cx, cy):
    button(1, cx, cy)
    for _ in range(fmt_steps): vm.tap('right'); time.sleep(.15)
    for _ in range(16): vm.tap('backspace')
    vm.type(label); time.sleep(.3); vm.tap('ret')


try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    privsep = seen(vm, r'AURORA PRIVSEP nexus-diskd pid=(\d+)', 0, 30)
    check('Aurora\'s root phase starts nexus-diskd (and the desktop runs as uid 1000)', privsep and re.search(r'desktop runs as uid=1000', vm.text()), privsep and privsep.group(0))
    w = vm.wait(r'AURORA WINDOW app=nexus.diskutil title=[^\n]* x=(-?\d+) y=(-?\d+)', seconds=60, fail=None); time.sleep(2)
    cx, cy = (int(w.group(1)) + 1, int(w.group(2)) + 29) if w else (481, 249)
    log = vm.text()
    bad = re.search(r'AURORA DISKUTIL RESULT op=format dev=/dev/\.\./etc/passwd ok=0 detail=not a device name', log)
    miss = re.search(r'AURORA DISKUTIL RESULT op=check dev=/dev/nosuchdisk ok=0', log)
    check('the helper refuses a path that is not a device and a missing disk', bad and miss, (bool(bad), bool(miss)))
    entries = listing(0); system = [e[0] for e in entries if 'system' in e]; usb = [e[0] for e in entries if e[0].startswith('sd') and 'system' not in e and e[0][-1].isalpha()]
    check('the list shows the system disk (marked) and the USB stick', system and usb, entries)
    stick_name = usb[0] if usb else 'sdb'; vm.shot('list')
    # Erase without the administrator's password: refused, nothing changes
    mark = len(vm.text()); select(stick_name, cx, cy); erase(1, 'TESTVOL', cx, cy)
    dialog = seen(vm, r'AURORA AUTH DIALOG action=org\.freedesktop\.udisks2\.modify-device', mark, 30); time.sleep(2); vm.shot('auth-dialog')
    vm.tap('esc')
    refused = seen(vm, r'AURORA DISKUTIL RESULT op=format dev=/dev/%s ok=0 detail=cancelled' % stick_name, mark, 30)
    check('Erase asks for an administrator (the Aurora dialog); Esc refuses it', dialog and refused and 'DISKD PARTITIONED' not in vm.text()[mark:], (bool(dialog), refused and refused.group(0)))
    time.sleep(1)
    # with the password: GPT + exFAT, mounted without a password
    mark = len(vm.text()); erase(1, 'TESTVOL', cx, cy)
    dialog = seen(vm, r'AURORA AUTH DIALOG action=org\.freedesktop\.udisks2\.modify-device', mark, 30); time.sleep(1.5)
    vm.type(PASSWORD); time.sleep(.3); vm.tap('ret')
    auth = seen(vm, r'AURORA AUTH AUTHORIZED action=org\.freedesktop\.udisks2\.modify-device', mark, 30)
    part = seen(vm, r'AURORA DISKUTIL PARTITIONED dev=/dev/%s part=/dev/(\S+)' % stick_name, mark, 90)
    fm = seen(vm, r'AURORA DISKUTIL FORMATTED dev=/dev/(\S+) type=exfat label=TESTVOL', mark, 90)
    rs = seen(vm, r'AURORA DISKUTIL DONE op=format status=(\d+)', mark, 90)
    am = seen(vm, r'AURORA DISKUTIL RESULT op=mount dev=/dev/(\S+) ok=1 detail=/media/nexus/TESTVOL', mark, 30)
    check('with the password: a GPT with one partition, exFAT by nexus-diskd, then mounted (no second dialog)',
          dialog and auth and part and fm and rs and rs.group(1) == '0' and am and 'org.freedesktop.udisks2.filesystem-mount' not in re.findall(r'AURORA AUTH DIALOG action=(\S+)', vm.text()[mark:]),
          (bool(dialog), bool(auth), part and part.group(0), fm and fm.group(0), rs and rs.group(0), am and am.group(0)))
    mounted = re.search(r'\[64\] MOUNT /dev/\S+ on /media/nexus/TESTVOL type exfat', vm.text()[mark:])
    check('the kernel mounted it for the service (exfat at /media/nexus/TESTVOL)', mounted, vm.text()[mark:][-800:])
    p1 = part.group(1) if part else stick_name + '1'; time.sleep(1.5)
    mark = len(vm.text()); select(p1, cx, cy, mark - 20000 if mark > 20000 else 0); button(2, cx, cy)
    um = seen(vm, r'AURORA DISKUTIL RESULT op=unmount dev=/dev/%s ok=1' % p1, mark, 30); time.sleep(1)
    button(0, cx, cy); fa = seen(vm, r'AURORA DISKUTIL RESULT op=check dev=/dev/%s ok=(\d) detail=([^\n]*)' % p1, mark, 60); time.sleep(1)
    button(2, cx, cy); mo = seen(vm, r'AURORA DISKUTIL RESULT op=mount dev=/dev/%s ok=1 detail=(\S+)' % p1, mark, 30)
    check('Unmount, First Aid (fsck.exfat, authorization kept) and Mount the volume', um and fa and fa.group(1) == '1' and mo and mo.group(1).startswith('/media/nexus/TESTVOL')
          and 'AURORA AUTH DIALOG' not in vm.text()[mark:], (bool(um), fa and fa.group(0), mo and mo.group(0)))
    vm.shot('exfat')
    mark = len(vm.text()); time.sleep(1); erase(2, 'Linux', cx, cy)
    e4 = seen(vm, r'AURORA DISKUTIL FORMATTED dev=/dev/%s type=ext4 label=Linux' % p1, mark, 90); seen(vm, r'AURORA DISKUTIL DONE op=format', mark, 90); time.sleep(3)
    m4 = seen(vm, r'AURORA DISKUTIL RESULT op=mount dev=/dev/%s ok=1 detail=/media/nexus/Linux' % p1, mark, 60)
    check('Erase the partition as ext4 and mount it (fuse2fs run by the service)', e4 and m4, (bool(e4), m4 and m4.group(0)))
    mark = len(vm.text()); time.sleep(1); erase(0, 'bad/name', cx, cy)
    hb = seen(vm, r'AURORA DISKUTIL RESULT op=format dev=/dev/%s ok=0 detail=the name has characters' % p1, mark, 30)
    check('a name with "/" is refused', hb, hb and hb.group(0))
    # Encrypt (LUKS2) - now possible on the FAT32 desktop: the service is root
    mark = len(vm.text()); time.sleep(1); select(stick_name, cx, cy, mark - 5000 if mark > 5000 else 0); button(4, cx, cy)
    vm.tap('tab'); vm.type('correct horse'); vm.tap('tab'); vm.type('correct horse'); vm.tap('ret')
    enc = seen(vm, r'AURORA DISKUTIL ENCRYPTED dev=/dev/%s mapper=(/dev/mapper/\S+)' % stick_name, mark, 180)
    em = seen(vm, r'AURORA DISKUTIL RESULT op=mount dev=/dev/mapper/(\S+) ok=1 detail=(\S+)', mark, 60)
    check('Encrypt: a LUKS2 volume with FAT32 inside, unlocked and mounted', enc and em, (enc and enc.group(0), em and em.group(0)))
    time.sleep(2); vm.shot('luks')
    if em:
        mark = len(vm.text()); vm.key('ctrl', True); vm.tap('r'); vm.key('ctrl', False); time.sleep(1)
        luks_part = next((e[0] for e in listing(mark) if e[0].startswith(stick_name) and e[0] != stick_name), p1)
        select(luks_part, cx, cy, mark); button(5, cx, cy)
        lk = seen(vm, r'AURORA DISKUTIL RESULT op=lock dev=\S+ ok=1', mark, 60)
        check('Lock unmounts and closes the LUKS volume (no dialog: the session unlocked it)', lk and 'AURORA AUTH DIALOG' not in vm.text()[mark:], lk and lk.group(0))
        if not lk: vm.tap('esc'); time.sleep(.5)   # a sheet left open must not swallow the next steps
    if system:
        mark = len(vm.text()); time.sleep(1); select(system[0], cx, cy, 0); button(1, cx, cy)
        sy = seen(vm, r'AURORA DISKUTIL REFUSED op=erase why=system', mark, 10)
        check('Erase on the system disk is refused', sy, sy and sy.group(0))
    mark = len(vm.text()); time.sleep(1); select(stick_name, cx, cy, 0); erase(0, 'nexususb', cx, cy)
    ff = seen(vm, r'AURORA DISKUTIL FORMATTED dev=/dev/(\S+) type=fat32 label=NEXUSUSB', mark, 90); seen(vm, r'AURORA DISKUTIL DONE op=format', mark, 90); time.sleep(3)
    mark2 = len(vm.text()); select(stick_name, cx, cy, 0); button(3, cx, cy)
    ej = seen(vm, r'AURORA DISKUTIL RESULT op=eject dev=/dev/%s ok=1 detail=([^\n]*)' % stick_name, mark2, 30); time.sleep(3)
    vm.key('ctrl', True); vm.tap('r'); vm.key('ctrl', False); time.sleep(1)
    gone = stick_name not in [e[0] for e in listing(mark2)]
    check('Erase the whole stick as FAT32 ("NEXUSUSB"), Eject: it leaves the list', ff and ej and gone, (ff and ff.group(0), ej and ej.group(0), listing(mark2)))
    vm.shot('ejected')
    vm.tap('esc'); seen(vm, r'DUTEST DONE', 0, 30)
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True); stick.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
