"""Aurora screen capture protocols: ext-foreign-toplevel-list-v1, ext-image-capture-source-v1, ext-image-copy-capture-v1
(arch/x86_64/aurora_screencopy.c) driven by /bin/capturetest (arch/x86_64/capture_user.c).

python -I tests/test_aurora_capture.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N[,M]]

The desktop disk (a writable copy; see AGENT_COMMON) gets out/desktop.elf, aurora-app, /bin/capturetest and the same
program as /bin/capturetest-denied, and ~/.aurora/screen-capture.conf allowing /bin/capturetest (System Settings >
Privacy > Screen Recording), then boots through a qcow2 overlay with "/bin/capturetest suite" as the desktop's
application, once per CPU count:
  * the capture globals are visible only to allowed programs (another executable, or the allowed one with LD_PRELOAD,
    does not see them);
  * output sessions: constraints, the first frame immediately with full damage, then frames that wait for damage and
    report it, a wrong-size buffer fails with buffer_constraints, ARGB8888, >= 10 frames/s with a change every frame,
    paint_cursors;
  * window sessions: the window's own pixels at its size, frames wait for its commits, a minimized window is still
    captured, a destroyed session fails its waiting frame, closing the window stops its sessions;
  * hostile requests end only their own connection with the right protocol error;
  * the menu-bar screen-sharing indicator comes after 1 s of capturing and goes with the session (serial markers);
  * no kernel or user fault.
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
WORK = Path(positional[0]) if positional else nexus_paths.runs('capture')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else nexus_paths.test_disk()   # a writable copy: staged in place
SMPS = [int(x) for x in (argv[argv.index('--smp') + 1] if '--smp' in argv else '2,1').split(',')]
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:400]), flush=True)


STAGED = ['bin/capturetest', 'bin/capturetest-denied', 'home/nexus/.aurora/screen-capture.conf']
aurora_vm.stage(DISK, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'bin/capturetest': OUT / 'capture_user.elf',
                       'bin/capturetest-denied': OUT / 'capture_user.elf', 'nexus/desktop.args': '--aurora\n/bin/capturetest\nsuite\n',
                       'home/nexus/.aurora/screen-capture.conf': '# System Settings > Privacy > Screen Recording\nallow=/bin/capturetest\n'})
try:
    for smp in SMPS:
        vm = desk_vm.DeskVm(WORK / ('smp%d' % smp), DISK, heads=1, accel=ACCEL, smp=smp, usb=True, vnc_heads=[])
        try:
            vm.wait(r'\[64\] AURORA READY', seconds=300)
            result = vm.wait(r'\[64\] CAPTEST RESULT (PASS|FAIL)[^\n]*', seconds=300, fail=None)
            log = vm.text()
            for name, state in re.findall(r'\[64\] CAPTEST (PASS|FAIL) ([^\n]*)', log): check('smp%d: %s' % (smp, state.strip()), name == 'PASS', state)
            check('smp%d: capture suite completed' % smp, result and result.group(1) == 'PASS', result.group(0) if result else 'no result')
            m = re.search(r'CAPTEST output throughput ([\d.]+) frames/s at (\d+x\d+)', log)
            if m: print('INFO smp%d output capture %s frames/s at %s' % (smp, m.group(1), m.group(2)), flush=True)
            held = log.find('CAPTEST holding a session'); released = log.find('CAPTEST session released')
            on = log.rfind('AURORA SCREEN SHARING on', 0, max(held, 0)); off = log.find('AURORA SCREEN SHARING off', max(held, 0))
            check('smp%d: the screen-sharing indicator shows while a session lives and goes with it' % smp,
                  held >= 0 and released > held and 0 <= on and off > held and 'SCREEN SHARING off' not in log[on:held], (held, on, released, off))
            check('smp%d: the refused programs were told so (Aurora log)' % smp, len(re.findall(r'AURORA CAPTURE CLIENT pid=\d+ exe=/bin/capturetest(-denied)? refused', log)) >= 2,
                  re.findall(r'AURORA CAPTURE CLIENT[^\n]*', log)[:6])
            check('smp%d: no kernel or user fault' % smp, 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
        finally:
            vm.close()
finally:
    # the desk disk is shared by the desk tests: leave nothing of this test behind
    aurora_vm.module('capture_fatput', ROOT / 'userland/fatput.py').edit(['fatput', str(DISK), *[x for p in STAGED for x in ('rm', p)]])
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
