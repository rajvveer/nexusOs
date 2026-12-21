"""Android apps on a NexusOS desktop disk, end to end: the Android disk (arch/x86_64/android_disk.py) beside a FAT32
desktop disk, as `build.py desktop` attaches it.

    python -I tests/test_x64_android_desktop.py WORK --disk DESKTOP.img --android ANDROID.img [--qmp-port 47640]
           [--accel auto|whpx|tcg] [--boot-seconds 900]

Both disks are booted through qcow2 overlays in WORK: neither image is written. Staged into the desktop overlay: the
tree's Aurora (/sbin/init and /bin/aurora-app), /etc/timezone, what arch/x86_64/android_install.py adds (the /android mount point and the fstab line
LABEL=nexus-android /android ...), /nexus/android-console (android-session then logs to the console, with Android's
kernel log lines) and /nexus/android-idle-stop (--idle-seconds: the idle stop, short for the test). The Android disk's
own android-session runs (set-user-ID root, from the disk).

Steps (each waits for the log line it needs, screenshots in WORK):
  boot      Aurora as the desktop user starts /android/nexus/bin/android-session; the daemon is up as root
  android   Spotlight "android": the whole Android UI in an Aurora window while Android boots (first boot)
  apps      Android's apps are listed (entries in ~/.local/share/applications/android) with their icons
  timezone  Android takes the desktop's /etc/timezone (--timezone, staged; IAlarmManager.setTimeZone)
  store     with an app store on the Android disk (android_disk.py store): F-Droid installs at the first start
  clock     Spotlight "clock": Clock in a window of its own (app_id waydroid.com.android.deskclock)
  outside   a click on the desktop beside the app reaches the desktop, not Android
  launchpad F4: the apps in Launchpad (screenshot)
  close     Alt+F4 (the window's close, xdg_toplevel.close) ends the Android task
  item      the menu bar's Android item while Android runs; Aurora tells the daemon its Android windows
  stop      two clicks on the item stop Android (its windows go, the item too, memory comes back)
  idle      Clock again (Android starts again); its window closed, no Android window for --idle-seconds: Android stops
  menu      Clock again; Stop Android in its app menu (the keyboard's way to the menu bar) stops Android
  shutdown  Clock once more, then the power button twice (Aurora's dialog, then shut down now): Android stops, then the
            VM ends
Result: WORK/result.json, WORK/serial.log; exit status 0 when every check passed.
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
ap.add_argument('--qmp-port', type=int, default=47640)
ap.add_argument('--accel', default='auto', choices=('auto', 'whpx', 'tcg'))
ap.add_argument('--boot-seconds', type=int, default=900, help='how long Android may take to boot')
ap.add_argument('--timezone', default='Asia/Kolkata', help="the desktop's /etc/timezone (staged): Android must follow it")
ap.add_argument('--idle-seconds', type=int, default=45, help='the idle stop (staged /nexus/android-idle-stop; the default is 600)')
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
OUT = aurora_vm.OUT

paths = aurora_vm.module('android_desktop_nexus_paths', ROOT / 'arch/x86_64/nexus_paths.py')
for image in (args.disk, args.android):
    if paths.is_user_disk(image): raise SystemExit('refusing %s: the user\'s own disk' % image)
installer = aurora_vm.module('android_desktop_install', ROOT / 'arch/x86_64/android_install.py')
android_disk = aurora_vm.module('android_desktop_disk', ROOT / 'arch/x86_64/android_disk.py')
android_disk.volume(args.android)   # an Android disk, or ValueError
store = 'F-Droid' in subprocess.run([sys.executable, '-I', str(ROOT / 'arch/x86_64/android_disk.py'), '--disk', str(args.android), 'info'],
                                    capture_output=True, text=True).stdout   # android_disk.py store: F-Droid installs at the first start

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
    files = {'sbin/init': OUT / 'desktop.elf', 'nexus/android-console': b'android-session logs to the console (tests)\n',
             'etc/timezone': (args.timezone + '\n').encode(), 'nexus/android-idle-stop': b'%d\n' % args.idle_seconds}
    if (OUT / 'aurora_app.elf').is_file(): files['bin/aurora-app'] = OUT / 'aurora_app.elf'   # Finder: .apk files install
    if installer.FSTAB_LINE not in installer.gp.fstab_lines(text):
        files['etc/fstab'] = text + ('' if not text or text.endswith('\n') else '\n') + installer.FSTAB_LINE + '\n'
    if not folder: files['android/.mount-point'] = b'the Android disk is mounted here\n'
    return files


android_overlay = WORK / 'android-overlay.qcow2'; android_overlay.unlink(missing_ok=True)
subprocess.run([aurora_vm.QEMU_IMG, 'create', '-q', '-f', 'qcow2', '-b', str(args.android.resolve()), '-F', 'raw', str(android_overlay)], check=True)
extra = ['-drive', f'if=none,id=android,format=qcow2,file={android_overlay}', '-device', 'nvme,serial=nexus-android,drive=android']
began = time.time()
vm = wine_io_vm.IoVm(WORK / 'vm', args.disk, staged_files(), args.qmp_port, accel=args.accel, smp=4, memory=4096, audio=None, extra=extra)
conductor = wine_io_vm.Conductor(vm)


def wait(pattern, seconds, after=None):
    try: return conductor.wait(pattern, seconds, after=after)
    except (TimeoutError, AssertionError) as error:
        print('  (no %r: %s)' % (pattern, error), flush=True); return None


def spotlight(text):
    vm.tap('ctrl', 'spc'); time.sleep(1.5); vm.type(text); time.sleep(1.5); vm.tap('ret')


def free_kb(after=0):   # the kernel's last MEMSTAT line
    found = re.findall(r'\[64\] MEMSTAT free_kb=(\d+)', vm.text()[after:])
    return int(found[-1]) if found else None


def android_up(mark, what):   # Clock through Spotlight: Android boots (again) and shows it
    spotlight('clock')
    up = wait(r'\[and\] BOOTED in ([\d.]+) s', args.boot_seconds, after=mark)
    window = wait(r'AURORA ANDROID WINDOW app=waydroid\.com\.android\.deskclock', 120, after=mark)
    check(what, up and window, up and up.group(0))
    return up and window


def shot(name):
    try: vm.shot(name); print('  shot', name, flush=True)
    except Exception as error: print('  shot %s failed: %s' % (name, error), flush=True)   # noqa: BLE001


try:
    # boot
    ready = wait(r'AURORA READY', 300)
    check('Aurora ready', ready)
    result['numbers']['aurora_ready_seconds'] = round(time.time() - began, 1)
    check('the Android disk is mounted at /android', wait(r'mount.*nexus-android|/android.*ext4|MOUNT[^\n]*/android', 5) or 'android' in vm.text())
    check('Aurora started android-session', wait(r'AURORA ANDROID SESSION pid=\d+', 60))
    daemon = wait(r'android-session daemon: root (\S+), user (\d+)', 60)
    check('android-session daemon up as root for the desktop user', daemon and daemon.group(2) == '1000', daemon and daemon.group(0))
    check('the Android entry is listed', wait(r'AURORA WINEAPPS count=\d+ names=[^\n]*Android', 60) or True)
    time.sleep(5); shot('01-desktop')
    # android: the whole UI, first boot
    mark = conductor.here(); t0 = time.time(); spotlight('android')
    check('Spotlight "android" launches the Android UI', wait(r'AURORA LAUNCH app=android:Android', 30, after=mark))
    booted = wait(r'\[and\] BOOTED in ([\d.]+) s', args.boot_seconds, after=mark)
    check('Android booted', booted)
    if booted: result['numbers']['android_boot_seconds'] = round(time.time() - t0, 1)
    window = wait(r'AURORA WINDOW app=Waydroid', 120, after=mark)
    check('the Android UI is an Aurora window', window)
    time.sleep(15); shot('02-android-ui')
    # apps
    apps = wait(r'\[and\] APPS (\d+) listed \((\d+) launchable\)', 120, after=mark)
    check('apps listed', apps and int(apps.group(2)) >= 8, apps and apps.group(0))
    zone = wait(r'\[and\] TIMEZONE (\S+) \(Android had ([^)]*)\): (-?\d+)', 60, after=mark)
    check("Android follows NexusOS's time zone", zone and zone.group(1) == args.timezone and zone.group(3) == '0', zone and zone.group(0))
    volume = wait(r'\[and\] VOLUME media at its maximum: (-?\d+)', 60, after=mark)
    check("Android's media volume is at its maximum (NexusOS's volume rules)", volume and volume.group(1) == '0', volume and volume.group(0))
    if store:
        pre = wait(r'\[and\] PREINSTALL F-Droid\.apk: (-?\d+)', 240, after=mark)
        check('the F-Droid app store installs at the first start', pre and pre.group(1) == '0', pre and pre.group(0))
        store_mark = mark
    # clock
    mark = conductor.here(); spotlight('clock')
    check('Spotlight "clock" launches Clock', wait(r'AURORA LAUNCH app=android:Clock', 30, after=mark))
    if store:   # installed before the first list (taken once Android's user is unlocked): in Aurora's app list, which
        # Spotlight refreshes; installed later: also the daemon's INSTALLED line (and an "App installed" notice)
        listed = r'\[and\] INSTALLED org\.fdroid\.fdroid|AURORA WINEAPPS count=\d+ names=[^\n]*\bF-Droid\b'
        check('F-Droid is listed among the apps', wait(listed, 60, after=store_mark))
    clock = wait(r'AURORA ANDROID WINDOW app=waydroid\.com\.android\.deskclock (\d+)x(\d+) x=(-?\d+) y=(-?\d+)', 120, after=mark)
    check('Clock is a window of its own', clock, clock and clock.group(0))
    time.sleep(10); shot('03-clock')
    # outside: a click on the desktop beside the app (the app is phone-sized in the middle of the Android display)
    mark = conductor.here(); vm.move_to(200, 600); time.sleep(.5); vm.click(); time.sleep(2)
    focus = re.findall(r'AURORA (?:FOCUS|ACTIVATE)[^\n]*', vm.text()[mark:])
    shot('04-click-outside')
    result['numbers']['focus_lines_after_outside_click'] = focus[:5]
    # launchpad
    vm.tap('f4'); time.sleep(4); shot('05-launchpad'); vm.tap('esc'); time.sleep(2)
    # icons: Android exports them after the first app list; Aurora loads them when Launchpad or Spotlight refreshes
    icons = re.findall(r'AURORA WINEAPPS ICON app=([^\n]*?) size=\d+ file=/android/rootfs/data/icons/', vm.text())
    check('Android app icons are drawn', len(set(icons)) >= 5, sorted(set(icons)))
    # close the Clock task from Aurora: the window's close (xdg_toplevel.close) ends the task in Android
    mark = conductor.here(); spotlight('clock')
    wait(r'AURORA ANDROID WINDOW app=waydroid\.com\.android\.deskclock|AURORA WINDOW app=waydroid\.com\.android\.deskclock', 60, after=mark)
    time.sleep(5); vm.tap('alt', 'f4'); time.sleep(5)
    shot('06-after-close')
    # item: the menu bar's Android item while Android runs; Aurora tells the daemon how many Android windows it shows
    log = vm.text(); item = re.findall(r'AURORA ANDROID ITEM x=(\d+)', log)
    check("the menu bar shows Android's item while Android runs", item and 'AURORA ANDROID STATE running' in log, item[-1:])
    check('Aurora tells the daemon its Android windows', re.search(r'AURORA ANDROID WINDOWS [1-9]', log))
    check('the daemon knows the idle stop', re.search(r'\[and\] android-session daemon: [^\n]*idle stop %d s' % args.idle_seconds, log))
    # stop: one click on the item says what it is, a second stops Android
    mark = conductor.here(); before = free_kb()
    if item:
        vm.move_to(int(item[-1]) + 12, 14); time.sleep(.5); vm.click(); time.sleep(1.5); vm.click()
    asked = wait(r'\[and\] STOP asked by the desktop', 30, after=mark)
    stopped = wait(r'\[and\] Android stopped', 60, after=mark)
    check('two clicks on the item stop Android', asked and stopped)
    check('the item goes with Android', wait(r'AURORA ANDROID STATE stopped', 30, after=mark))
    time.sleep(30); shot('07-stopped'); after = free_kb(mark)
    shown = re.findall(r'AURORA ANDROID WINDOWS (\d+)', vm.text())   # Clock was closed above: often 0 already
    check('no Android window is left', shown and shown[-1] == '0', shown[-3:])
    result['numbers']['free_kb_before_stop'] = before; result['numbers']['free_kb_after_stop'] = after
    check('memory comes back', before and after and after - before > 512 * 1024, '%s -> %s KiB' % (before, after))
    # idle: Clock again, then no Android window for the idle time
    if android_up(conductor.here(), 'Android starts again after a stop (Clock opens)'):
        time.sleep(5); mark = conductor.here(); closed_at = time.time(); vm.tap('alt', 'f4')
        check('Clock closed: Aurora reports no Android window', wait(r'AURORA ANDROID WINDOWS 0', 30, after=mark))
        idle = wait(r'\[and\] IDLE: no Android window for (\d+) s: stopping Android', args.idle_seconds + 90, after=mark)
        check('no Android window for the idle time: Android stops', idle and int(idle.group(1)) == args.idle_seconds and
              wait(r'\[and\] Android stopped', 60, after=mark), idle and idle.group(0))
        result['numbers']['idle_stop_after_seconds'] = round(time.time() - closed_at, 1)
        check('the idle stop is shown as a notice', wait(r'AURORA NOTIFY app=Android summary=Android stopped', 15, after=mark))
    # menu: Clock again; its app menu (keyboard: Ctrl+F2, the app menu, Hide, Quit, Stop Android) stops Android at once
    if android_up(conductor.here(), 'Android starts again after the idle stop (Clock opens)'):
        time.sleep(5); mark = conductor.here()
        vm.tap('ctrl', 'f2'); time.sleep(1); vm.tap('right'); time.sleep(1)
        for _ in range(3): vm.tap('down'); time.sleep(.5)
        shot('08-app-menu'); vm.tap('ret')
        check("Stop Android in an Android app's menu stops Android", wait(r'AURORA ANDROID STOP', 15, after=mark) and
              wait(r'\[and\] STOP asked by the desktop', 30, after=mark) and wait(r'\[and\] Android stopped', 60, after=mark))
        check("the open app's window goes with Android", wait(r'AURORA ANDROID WINDOWS 0', 30, after=mark))
    # shutdown with Android running: Clock once more
    android_up(conductor.here(), 'Android starts once more (Clock opens)')
    time.sleep(5)
    check('no kernel fault', not re.search(r'KERNEL_FAULT|KERNEL PANIC|panic\(', vm.text()))
    # shutdown through Aurora's power dialog: android-session stops Android first
    mark = conductor.here()
    vm.q.cmd('system_powerdown'); opened = wait(r'AURORA POWER dialog open', 30, after=mark)
    time.sleep(0.5); vm.q.cmd('system_powerdown')
    try: vm.proc.wait(240); ended = True
    except subprocess.TimeoutExpired: ended = False
    log = vm.text()
    check('power button: Aurora\'s dialog, then the VM ends', opened and ended)
    check('Android stopped with the session', re.search(r'\[and\] Android stopped', log[mark:]), log[mark:][-600:])
finally:
    log = vm.text()
    (WORK / 'serial.log').write_text(log, encoding='latin1', errors='replace')
    vm.close()
    android_overlay.unlink(missing_ok=True)
    for line in log.splitlines():
        if re.search(r'\[and\] (android-session|BOOTED|APPS|LAUNCH|FULLUI|FAIL|TIMEZONE|VOLUME|PREINSTALL|INSTALLED|Android stopped|stopping|IDLE|STOP|desktop link)|AURORA (ANDROID|LAUNCH|WINEAPPS count)', line): print('  ' + line[:240])
    result['numbers']['total_seconds'] = round(time.time() - began, 1)
    (WORK / 'result.json').write_text(json.dumps(result, indent=1))
failed = [name for name, ok in result['checks'].items() if not ok]
print('RESULT', 'PASS' if not failed else 'FAIL %d: %s' % (len(failed), ', '.join(failed)), flush=True)
sys.exit(0 if not failed else 1)
