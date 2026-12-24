"""Crash notices on the Aurora desktop (arch/x86_64/aurora_crash.c; kernel side crashlog.c), stab3 wave 3.

python -I tests/test_aurora_crash.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]
(desk group: desk_overlay_run.py:{work} test_aurora_crash.py - the read-only desk disk through qcow2 overlays)

The desktop disk gets out/desktop.elf, aurora-app, /bin/stab64 (stab_user.c) as the desktop's application in mode
"segv", the crash log opted in (/nexus/crash/pstore.bin) and a crash archive as the kernel leaves it after a panic
(<dir>/crash-*.txt + LATEST "file kind reason"), staged in both possible directories: the kernel archives into
/var/log/nexus-crash on a POSIX root with /var/log and into /nexus/crash otherwise (the FAT32 desktop disk). One boot:
  * the kernel's crash log is on; Aurora takes the directory from /proc/sys/kernel/nexus_crash_dir (not a guess);
  * Aurora shows "NexusOS restarted because of a problem" for LATEST once and records it in ~/.aurora/crash-seen;
  * the application dies from SIGSEGV (raised through tgkill, an I/O-free system call); the kernel writes
    <dir>/user/stab64-<pid>-<time>.txt and Aurora names that report in its "quit unexpectedly" notice instead of the
    generic "An application exited" message;
  * no kernel fault, the desktop keeps running.
"""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import nexus_paths  # noqa: E402
import desk_vm  # noqa: E402
import aurora_vm  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else nexus_paths.runs('aurora_crash')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else nexus_paths.test_disk()
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
WORK.mkdir(parents=True, exist_ok=True)
ARCHIVES = ('var/log/nexus-crash', 'nexus/crash')
REPORT = 'crash-20261112-120000.txt'
LATEST = f'{REPORT} panic test: simulated panic of the previous boot\n'
aurora_vm.stage(DISK, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'bin/stab64': OUT / 'stab_user.elf',
                       'nexus/desktop.args': '--aurora\n/bin/stab64\nsegv\n', 'nexus/crash/pstore.bin': bytes(128 * 1024),
                       **{f'{a}/{REPORT}': 'NexusOS kernel crash report (simulated by tests/test_aurora_crash.py)\n' for a in ARCHIVES},
                       **{f'{a}/LATEST': LATEST for a in ARCHIVES}})
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:300]), flush=True)


vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[])
try:
    ready = vm.wait(r'\[64\] CRASHLOG (ready: (\S+)|off[^\n]*)', seconds=300, fail=None)
    check('the crash log is on (' + str(ready.group(2)) + ')', ready.group(2) in ['/' + a for a in ARCHIVES], ready.group(0))
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    boot = vm.wait(r'\[64\] AURORA CRASH NOTICE boot kind=(\S+) file=(\S+)', seconds=60, fail=None)
    check('"NexusOS restarted because of a problem" for LATEST', boot and boot.group(1) == 'panic' and boot.group(2) == REPORT, boot and boot.group(0))
    segv = vm.wait(r'STAB SEGV NOW pid=(\d+)', seconds=60, fail=None)
    app = vm.wait(r'\[64\] AURORA CRASH NOTICE app pid=(\d+) signal=(\d+) report=(\S+)', seconds=60, fail=None)
    log = vm.text()
    kernel = re.search(r'\[64\] CRASHLOG user crash pid=\S+ stab64 SIGSEGV', log)
    check('the kernel reports the user crash', kernel, re.findall(r'[^\n]*CRASHLOG[^\n]*', log)[-4:])
    check('Aurora names the kernel report in its notice (stab64-<pid>-*.txt)',
          app and segv and app.group(1) == segv.group(1) and app.group(2) == '11' and re.fullmatch(r'stab64-%s-\S+\.txt' % segv.group(1), app.group(3)),
          app and app.group(0))
    exited = vm.wait(r'\[64\] AURORA CHILD EXIT pid=%s status=(\d+)' % (segv.group(1) if segv else 'NONE'), seconds=30, fail=None)
    check('the reaper saw the crash (wait status = SIGSEGV)', exited and int(exited.group(1)) & 127 == 11, exited and exited.group(0))
    log = vm.text()
    init_exit = re.search(r'\[64\] (USER|PROCESS)_EXIT pid=0x0+1 ', log)
    check('no kernel fault, Aurora (pid 1) keeps running', 'KERNEL_FAULT' not in log and not init_exit,
          re.findall(r'[^\n]*KERNEL_FAULT[^\n]*', log)[:3] or (init_exit and init_exit.group(0)))
finally:
    vm.close()
    # a writable desk disk is shared by the desk tests: leave nothing behind
    staged = [x for a in ARCHIVES for x in ('rm', f'{a}/LATEST', 'rm', f'{a}/{REPORT}')]
    aurora_vm.module('crash_fatput', ROOT / 'userland/fatput.py').edit(['fatput', str(DISK), *staged, 'rm', 'bin/stab64', 'rm', 'nexus/crash/pstore.bin'])
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
