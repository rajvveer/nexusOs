"""Disk Utility (arch/x86_64/aurora_diskutil.c) through the root disk service nexus-diskd (desk3b) on the FAT32 desktop
with a USB stick, driven like a user.

python -I tests/test_aurora_diskutil.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; needs media_install.py --groups disktools) boots with a blank 128 MiB USB stick (a qcow2
in WORK), /usr/libexec/{nexus-diskd,nexus-polkitd,nexus-auth} (Aurora's root phase starts the service and the broker)
and an administrator account nexus with a password (autologin, so no greeter). The helper refuses bad device names,
missing disks, a name with "/" and the system disk on the command line; then in the window:
  the list shows the system disk (marked) and the stick; Erase on the whole stick asks for an administrator (the password
  dialog, polkit modify-device): Esc refuses it and nothing changes, the password lets the service make a GPT with one
  partition and format it as exFAT "TESTVOL"; the new volume is mounted without a password (the active session's
  filesystem-mount); Unmount, First Aid (fsck.exfat; the authorization is kept 5 minutes), Mount
  (/media/nexus/TESTVOL) work; Erase the partition as ext4 and Mount it (fuse2fs as root, nosuid,nodev); a name with "/"
  is refused in the sheet; Encrypt makes a LUKS2 volume with FAT32 inside, mounted; Lock closes it, Unlock opens it with
  its password; the system disk cannot be erased, neither in the window nor by the service; Erase the whole stick as
  FAT32 (the open LUKS volume is closed first), then Eject: the stick leaves the list; no kernel or user fault.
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
WORK = Path(positional[0]) if positional else desk_vm.nexus_paths.runs('diskutil')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(desk_vm.nexus_paths.desk_source())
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
export AURORA_UI_TRACE=1; A=/bin/aurora-app
$A diskutil-helper format /dev/../etc/passwd fat32 X
$A diskutil-helper check /dev/nosuchdisk
ROOT=$(sed -n 's,^/dev/\([a-z]*\)[0-9]* / .*,\1,p' /proc/self/mounts); $A diskutil-helper format /dev/$ROOT fat32 X
for D in sda sdb; do if [ $D != $ROOT ]; then $A diskutil-helper format /dev/$D fat32 bad/name; fi; done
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


APP = 'nexus.diskutil'


def select(name, after=0):
    """The row of the disk or volume NAME: the rows are in the order of the last list."""
    names = [e[0] for e in listing(after)]
    if name not in names: return False
    rows = [c for c in vm.controls(APP) if c[0] == 'row']; c = rows[names.index(name)]; vm.goto(c[2], c[3]); time.sleep(.3); vm.click(); time.sleep(.6); return True


def erase(fmt, label):
    """The Erase sheet: name, format, the red button."""
    vm.press(APP, 'Erase'); vm.key('ctrl', True); vm.tap('a'); vm.key('ctrl', False); vm.type(label); vm.press(APP, fmt, 'segment'); vm.shot('erase-' + fmt); vm.press(APP, 'Erase', nth=-1)


try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    privsep = seen(vm, r'AURORA PRIVSEP nexus-diskd pid=(\d+)', 0, 30)
    check('Aurora\'s root phase starts nexus-diskd (and the desktop runs as uid 1000)', privsep and re.search(r'desktop runs as uid=1000', vm.text()), privsep and privsep.group(0))
    vm.wait(r'AURORA WINDOW app=nexus.diskutil title=', seconds=60, fail=None); time.sleep(2)
    log = vm.text()
    bad = re.search(r'AURORA DISKUTIL RESULT op=format dev=/dev/\.\./etc/passwd ok=0 detail=not a device name', log)
    miss = re.search(r'AURORA DISKUTIL RESULT op=check dev=/dev/nosuchdisk ok=0', log)
    check('the helper refuses a path that is not a device and a missing disk', bad and miss, (bool(bad), bool(miss)))
    entries = listing(0); system = [e[0] for e in entries if 'system' in e]; usb = [e[0] for e in entries if e[0].startswith('sd') and 'system' not in e and e[0][-1].isalpha()]
    check('the list shows the system disk (marked) and the USB stick', system and usb, entries)
    stick_name = usb[0] if usb else 'sdb'; vm.shot('list')
    # Erase without the administrator's password: refused, nothing changes
    mark = len(vm.text()); select(stick_name); erase('exFAT', 'TESTVOL')
    dialog = seen(vm, r'AURORA AUTH DIALOG action=org\.freedesktop\.udisks2\.modify-device', mark, 30); time.sleep(2); vm.shot('auth-dialog')
    vm.tap('esc')
    refused = seen(vm, r'AURORA DISKUTIL RESULT op=format dev=/dev/%s ok=0 detail=cancelled' % stick_name, mark, 30)
    check('Erase asks for an administrator (the password dialog); Esc refuses it', dialog and refused and 'DISKD PARTITIONED' not in vm.text()[mark:], (bool(dialog), refused and refused.group(0)))
    time.sleep(1)
    # with the password: GPT + exFAT, mounted without a password
    mark = len(vm.text()); erase('exFAT', 'TESTVOL')
    dialog = seen(vm, r'AURORA AUTH DIALOG action=org\.freedesktop\.udisks2\.modify-device', mark, 30); time.sleep(1.5)
    vm.type(PASSWORD); time.sleep(.3); vm.tap('ret')
    auth = seen(vm, r'AURORA AUTH AUTHORIZED action=org\.freedesktop\.udisks2\.modify-device', mark, 30)
    part = seen(vm, r'AURORA DISKUTIL PARTITIONED dev=/dev/%s part=/dev/(\S+)' % stick_name, mark, 90)
    fm = seen(vm, r'AURORA DISKUTIL FORMATTED dev=/dev/(\S+) type=exfat label=TESTVOL', mark, 90)
    rs = seen(vm, r'AURORA DISKUTIL DONE op=format status=(\d+)', mark, 90)
    am = seen(vm, r'AURORA DISKUTIL RESULT op=mount dev=/dev/(\S+) ok=1 detail=/media/nexus/TESTVOL', mark, 30)
    asks = seen(vm, r'AURORA AUTH ASKS Disk Utility wants to erase /dev/%s \([^\n]*MB\) and format it as exFAT' % stick_name, mark, 5); passed = re.search(r'DISKD ASKS uid=1000 action=org\.freedesktop\.udisks2\.modify-device: Disk Utility wants to erase /dev/%s' % stick_name, vm.text()[mark:])
    check('the disk service itself opens the dialog, which names the operation, the drive and its size', asks and passed, (bool(asks), bool(passed), re.findall(r'AURORA AUTH ASKS[^\n]*', vm.text()[mark:])))
    check('with the password: a GPT with one partition, exFAT by nexus-diskd, then mounted (no second dialog)',
          dialog and auth and part and fm and rs and rs.group(1) == '0' and am and 'org.freedesktop.udisks2.filesystem-mount' not in re.findall(r'AURORA AUTH DIALOG action=(\S+)', vm.text()[mark:]),
          (bool(dialog), bool(auth), part and part.group(0), fm and fm.group(0), rs and rs.group(0), am and am.group(0)))
    mounted = re.search(r'\[64\] MOUNT /dev/\S+ on /media/nexus/TESTVOL type exfat', vm.text()[mark:])
    check('the kernel mounted it for the service (exfat at /media/nexus/TESTVOL)', mounted, vm.text()[mark:][-800:])
    p1 = part.group(1) if part else stick_name + '1'; time.sleep(1.5)
    mark = len(vm.text()); select(p1); vm.press(APP, 'Unmount')
    um = seen(vm, r'AURORA DISKUTIL RESULT op=unmount dev=/dev/%s ok=1' % p1, mark, 30); time.sleep(1)
    vm.press(APP, 'First Aid'); fa = seen(vm, r'AURORA DISKUTIL RESULT op=check dev=/dev/%s ok=(\d) detail=([^\n]*)' % p1, mark, 60); time.sleep(1)
    vm.press(APP, 'Mount'); mo = seen(vm, r'AURORA DISKUTIL RESULT op=mount dev=/dev/%s ok=1 detail=(\S+)' % p1, mark, 30)
    check('Unmount, First Aid (fsck.exfat, authorization kept) and Mount the volume', um and fa and fa.group(1) == '1' and mo and mo.group(1).startswith('/media/nexus/TESTVOL')
          and 'AURORA AUTH DIALOG' not in vm.text()[mark:], (bool(um), fa and fa.group(0), mo and mo.group(0)))
    vm.shot('exfat')
    mark = len(vm.text()); time.sleep(1); erase('ext4', 'Linux')
    e4 = seen(vm, r'AURORA DISKUTIL FORMATTED dev=/dev/%s type=ext4 label=Linux' % p1, mark, 90); seen(vm, r'AURORA DISKUTIL DONE op=format', mark, 90); time.sleep(3)
    m4 = seen(vm, r'AURORA DISKUTIL RESULT op=mount dev=/dev/%s ok=1 detail=/media/nexus/Linux' % p1, mark, 60)
    check('Erase the partition as ext4 and mount it (fuse2fs run by the service)', e4 and m4, (bool(e4), m4 and m4.group(0)))
    mark = len(vm.text()); time.sleep(1); erase('FAT32', 'bad/name')
    time.sleep(1); open_sheet = [c for c in vm.controls(APP) if c[0] == 'segment']; early = re.search(r'AURORA DISKUTIL RESULT op=format dev=/dev/%s ok=0 detail=the name has characters' % stick_name, log)
    check('a name with "/" is refused: the sheet stays open and starts nothing, the helper says why', open_sheet and early and 'AURORA DISKUTIL START' not in vm.text()[mark:], (open_sheet, bool(early)))
    vm.press(APP, 'Cancel')
    # Encrypt (LUKS2), also on the FAT32 desktop: the service is root
    mark = len(vm.text()); time.sleep(1); select(stick_name); vm.press(APP, 'Erase'); vm.press(APP, 'FAT32', 'segment'); vm.press(APP, 'Encrypt with a password', 'switch'); time.sleep(.3)
    vm.press(APP, re.compile(''), 'field', nth=1); vm.type('correct horse'); vm.press(APP, re.compile(''), 'field', nth=2); vm.type('correct horse'); vm.shot('encrypt'); vm.press(APP, 'Erase', nth=-1)
    enc = seen(vm, r'AURORA DISKUTIL ENCRYPTED dev=/dev/%s mapper=(/dev/mapper/\S+)' % stick_name, mark, 180)
    em = seen(vm, r'AURORA DISKUTIL RESULT op=mount dev=/dev/mapper/(\S+) ok=1 detail=(\S+)', mark, 60)
    check('Encrypt: a LUKS2 volume with FAT32 inside, unlocked and mounted', enc and em, (enc and enc.group(0), em and em.group(0)))
    time.sleep(3); vm.shot('luks')
    if em:
        luks_part = next((e[0] for e in listing(mark) if e[1] == 'crypto_LUKS'), p1); mark = len(vm.text()); select(luks_part); vm.press(APP, 'Lock')
        lk = seen(vm, r'AURORA DISKUTIL RESULT op=lock dev=\S+ ok=1', mark, 60); time.sleep(3)
        check('Lock unmounts and closes the LUKS volume (no dialog: the session unlocked it)', lk and 'AURORA AUTH DIALOG' not in vm.text()[mark:], (lk and lk.group(0), listing(mark)))
        mark = len(vm.text()); vm.press(APP, 'Unlock'); time.sleep(.6); vm.type('correct horse'); vm.tap('ret')
        ul = seen(vm, r'AURORA DISKUTIL RESULT op=unlock dev=/dev/%s ok=1 detail=(/dev/mapper/\S+)' % luks_part, mark, 60); again = seen(vm, r'AURORA DISKUTIL RESULT op=mount dev=/dev/mapper/\S+ ok=1', mark, 60); time.sleep(3)
        check('Unlock asks for the volume\'s password, opens it and mounts it', ul and again and 'AURORA AUTH DIALOG' not in vm.text()[mark:], (ul and ul.group(0), bool(again)))
    if system:
        mark = len(vm.text()); time.sleep(1); vm.tap('esc'); time.sleep(.4); vm.tap('esc'); time.sleep(.4); select(system[0]); vm.press(APP, 'Erase'); time.sleep(.5); sheet = [c for c in vm.controls(APP) if c[0] == 'segment']; helper = re.search(r'AURORA DISKUTIL RESULT op=format dev=/dev/%s ok=0 detail=(?:DENIED )?this disk holds the running system' % system[0], vm.text())
        check('the system disk cannot be erased: its button opens nothing and the service refuses it', not sheet and helper, (sheet, bool(helper)))
    mark = len(vm.text()); time.sleep(1); select(stick_name); erase('FAT32', 'nexususb')
    ff = seen(vm, r'AURORA DISKUTIL FORMATTED dev=/dev/(\S+) type=fat32 label=NEXUSUSB', mark, 90); seen(vm, r'AURORA DISKUTIL DONE op=format', mark, 90); time.sleep(3)
    mark2 = len(vm.text()); select(stick_name); vm.press(APP, 'Eject')
    ej = seen(vm, r'AURORA DISKUTIL RESULT op=eject dev=/dev/%s ok=1 detail=([^\n]*)' % stick_name, mark2, 30); time.sleep(3)
    gone = stick_name not in [e[0] for e in listing(mark2)]
    check('Erase the whole stick as FAT32 ("NEXUSUSB"), Eject: it leaves the list', ff and ej and gone, (ff and ff.group(0), ej and ej.group(0), listing(mark2)))
    vm.shot('ejected')
    vm.shut(APP); seen(vm, r'DUTEST DONE', 0, 30)
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True); stick.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
