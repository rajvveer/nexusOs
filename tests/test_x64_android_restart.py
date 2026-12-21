"""Android's data across restarts: Android booted again on the data its earlier boots wrote, after NexusOS restarts and
after the container stops and starts within one NexusOS session (a user's Android disk lives through both).

    python -I tests/test_x64_android_restart.py WORK --disk DESKTOP.img --android ANDROID.img [--qmp-port 47650]
           [--accel auto|whpx|tcg] [--boot-seconds 900] [--first-only] [--keep]

Both disks are booted through qcow2 overlays in WORK: neither image is written. The Android overlay is kept from one VM
to the next (deleted at the end); each VM stages the tree's Aurora as test_x64_android_desktop.py does.

  first     VM 1: Spotlight "android": Android's first boot on fresh data (its whole UI, then its app list), then
            Spotlight "clock": Clock in its window; Android runs a while, then the power button: Android stops with the
            session, NexusOS powers off
  reboot    VM 2 on the same Android data: Spotlight "android", Android boots on what its first boot wrote (the
            desktop disk is a fresh overlay again: Aurora lists Android's apps once Android listed them), then Clock
  restart   (VM 2) the menu bar's Android item twice: Android stops; Spotlight "clock": it boots again within the same
            NexusOS session; then the power button
Each stop must be Android's own shutdown (ShutdownThread, under 20 s). Each Android boot must be healthy: BOOTED, Clock's window, and in that boot no app crash (am_crash), no system_server
restart and no state file read back empty (BatteryStats "version got 0", XmlPullParserException).
--first-only stops after VM 1; --keep leaves the Android overlay (WORK/android-overlay.qcow2) for a look at what
Android's data on the disk became.
Result: WORK/result.json, WORK/vmN/serial.log; exit status 0 when every check passed.
"""
from pathlib import Path
import argparse
import json
import re
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import aurora_vm  # noqa: E402
import wine_io_vm  # noqa: E402

ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path)
ap.add_argument('--disk', type=Path, required=True, help='a FAT32 desktop disk (never written: booted through an overlay)')
ap.add_argument('--android', type=Path, required=True, help='an Android disk made by android_disk.py create (never written)')
ap.add_argument('--qmp-port', type=int, default=47650)
ap.add_argument('--accel', default='auto', choices=('auto', 'whpx', 'tcg'))
ap.add_argument('--boot-seconds', type=int, default=900, help='how long one Android boot may take')
ap.add_argument('--settle', type=int, default=90, help='seconds Android runs after its first boot before NexusOS shuts down')
ap.add_argument('--first-only', action='store_true', help='only VM 1')
ap.add_argument('--keep', action='store_true', help='keep the Android overlay')
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
OUT = aurora_vm.OUT

paths = aurora_vm.module('android_restart_nexus_paths', ROOT / 'arch/x86_64/nexus_paths.py')
for image in (args.disk, args.android):
    if paths.is_user_disk(image): raise SystemExit('refusing %s: the user\'s own disk' % image)
installer = aurora_vm.module('android_restart_install', ROOT / 'arch/x86_64/android_install.py')
android_disk = aurora_vm.module('android_restart_disk', ROOT / 'arch/x86_64/android_disk.py')
android_disk.volume(args.android)   # an Android disk, or ValueError

result = {'checks': {}, 'numbers': {}}
def check(name, ok, detail=''):
    result['checks'][name] = bool(ok)
    print(('PASS ' if ok else 'FAIL ') + name + ('' if ok or not detail else ': ' + str(detail)[:300]), flush=True)
    return ok


def staged_files():
    d = installer.gp.Disk(args.disk, readonly=True)
    try:
        fstab = d.read(installer.FSTAB); text = fstab.decode('utf-8', 'replace') if fstab else ''
        folder = d.directory(installer.MOUNT_POINT) is not None
    finally: d.close()
    files = {'sbin/init': OUT / 'desktop.elf', 'nexus/android-console': b'android-session logs to the console (tests)\n'}
    if installer.FSTAB_LINE not in installer.gp.fstab_lines(text):
        files['etc/fstab'] = text + ('' if not text or text.endswith('\n') else '\n') + installer.FSTAB_LINE + '\n'
    if not folder: files['android/.mount-point'] = b'the Android disk is mounted here\n'
    return files


android_overlay = WORK / 'android-overlay.qcow2'; android_overlay.unlink(missing_ok=True)
subprocess.run([aurora_vm.QEMU_IMG, 'create', '-q', '-f', 'qcow2', '-b', str(args.android.resolve()), '-F', 'raw', str(android_overlay)], check=True)
extra = ['-drive', f'if=none,id=android,format=qcow2,file={android_overlay}', '-device', 'nvme,serial=nexus-android,drive=android']
began = time.time()
vm = conductor = None


def boot_vm(n):
    global vm, conductor
    vm = wine_io_vm.IoVm(WORK / ('vm%d' % n), args.disk, staged_files(), args.qmp_port, accel=args.accel, smp=4, memory=4096, audio=None, extra=extra)
    conductor = wine_io_vm.Conductor(vm)
    ready = conductor.wait(r'AURORA READY', 300)
    check('VM %d: Aurora ready' % n, ready)
    check('VM %d: android-session daemon up' % n, conductor.wait(r'\[and\] android-session daemon: root', 90))
    time.sleep(5)


def spotlight(text):
    vm.tap('ctrl', 'spc'); time.sleep(1.5); vm.type(text); time.sleep(1.5); vm.tap('ret')


def android_boot(name, first=False):
    """One Android boot, checked for its health; True when Clock opened. A VM's first Android boot goes through
    Spotlight "android" (each VM's desktop disk is a fresh overlay: Clock is no entry before Android lists its apps),
    a later one through Spotlight "clock"."""
    mark = conductor.here(); t0 = time.time(); spotlight('android' if first else 'clock')
    booted = conductor.wait(r'\[and\] BOOTED in ([\d.]+) s', args.boot_seconds, after=mark)
    if booted: result['numbers'][name + '_boot_seconds'] = round(time.time() - t0, 1)
    if first and booted:
        ui = conductor.wait(r'AURORA WINDOW app=Waydroid', 120, after=mark)
        apps = conductor.wait(r'\[and\] APPS (\d+) listed \((\d+) launchable\)', 180, after=mark)
        check('%s: the Android UI opens and its apps are listed' % name, ui and apps, apps and apps.group(0))
        time.sleep(10); spotlight('clock')
    window = booted and conductor.wait(r'AURORA ANDROID WINDOW app=waydroid\.com\.android\.deskclock', 120, after=mark)
    check('%s: Android boots and Clock opens' % name, booted and window, booted and booted.group(0))
    time.sleep(20)   # the apps Android starts after its boot
    text = vm.text()[mark:]
    crashes = re.findall(r'I/am_crash\( *\d+\): \[\d+,\d+,([^,]+),', text)
    restarts = len(re.findall(r'D/AndroidRuntime\( *\d+\): >>>>>> START com\.android\.internal\.os\.ZygoteInit', text))
    empty = re.findall(r'version got 0, expected|XmlPullParserException[^\n]*', text)
    result['numbers'][name + '_crashes'] = len(crashes); result['numbers'][name + '_zygote_starts'] = restarts
    check('%s: no app crashes' % name, not crashes, sorted(set(crashes)))
    check('%s: Android started once (no system_server restart)' % name, restarts <= 1, restarts)
    check('%s: no state file read back empty' % name, not empty, empty[:3])
    return bool(booted and window)


def orderly(mark, what):
    """Android stopped through its own shutdown (ShutdownActivity: system_server's ShutdownThread saved its state)."""
    text = vm.text()[mark:]
    took = re.search(r'\[and\] Android stopped in ([\d.]+) s', text)
    if took: result['numbers'][what.replace(' ', '_') + '_seconds'] = float(took.group(1))
    check("%s is Android's own shutdown" % what, re.search(r'\[and\] stopping Android \(its own shutdown\)', text) and
          re.search(r'ShutdownThread', text) and took and float(took.group(1)) < 20, took and took.group(0))


def power_off(n):
    mark = conductor.here()
    vm.q.cmd('system_powerdown'); opened = conductor.wait(r'AURORA POWER dialog open', 30, after=mark)
    time.sleep(0.5); vm.q.cmd('system_powerdown')
    try: vm.proc.wait(240); ended = True
    except subprocess.TimeoutExpired: ended = False
    check('VM %d: the power button ends Android and NexusOS' % n, opened and ended and re.search(r'\[and\] Android stopped', vm.text()[mark:]))
    orderly(mark, 'VM %d power-off' % n)


def finish_vm():
    global vm
    if not vm: return
    log = vm.text()
    (vm.work / 'serial.log').write_text(log, encoding='latin1', errors='replace')
    vm.close(); vm = None


try:
    # first: Android's first boot, then NexusOS shuts down
    boot_vm(1)
    android_boot('first boot', first=True)
    time.sleep(args.settle)
    power_off(1); finish_vm()
    if not args.first_only:
        # reboot: the same Android data after NexusOS restarted
        boot_vm(2)
        android_boot('after a NexusOS restart', first=True)
        # restart: the container stopped and started again within this session
        item = re.findall(r'AURORA ANDROID ITEM x=(\d+)', vm.text())
        mark = conductor.here()
        if item: vm.move_to(int(item[-1]) + 12, 14); time.sleep(.5); vm.click(); time.sleep(1.5); vm.click()
        check('the menu bar item stops Android', item and conductor.wait(r'\[and\] Android stopped', 90, after=mark))
        orderly(mark, 'the menu bar stop')
        time.sleep(10)
        android_boot('after a stop in the same session')
        power_off(2)
finally:
    finish_vm()
    if not args.keep: android_overlay.unlink(missing_ok=True)
    result['numbers']['total_seconds'] = round(time.time() - began, 1)
    (WORK / 'result.json').write_text(json.dumps(result, indent=1))
failed = [name for name, ok in result['checks'].items() if not ok]
print('RESULT', 'PASS' if not failed else 'FAIL %d: %s' % (len(failed), ', '.join(failed)), flush=True)
sys.exit(0 if not failed else 1)
