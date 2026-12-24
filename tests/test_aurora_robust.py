"""Aurora (pid 1) and a client that does what no program should: arch/x86_64/aurora_robust_user.c, in one boot.

    python -I tests/test_aurora_robust.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk is only read: a small qcow2 overlay in WORK gets the tree's desktop, applications and the client. Checked:
  * after every case - popups whose surfaces are gone, a picture 20000 pixels wide, rectangles, subsurfaces, objects,
    surfaces, MIME types, pictures and connections without end, a picture whose memory is cut, a screenshot into a pipe - another
    connection gets its answer from Aurora within two seconds (a picture in a file whose FUSE daemon never answers: the case
    "first" of tests/test_x64_fuse.py);
  * the connections that went too far ended for the right reason, and a window title cannot add a line to the log;
  * an application still opens its window; Super+L locks from inside the overview, nothing of which stays on the lock
    screen, and the keyboard goes back to that window;
  * no kernel fault, and no fault of a program beside the one of Aurora that the cut picture causes (libwayland turns it
    into an error of that client).
"""
from pathlib import Path
import re
import sys
import time
from PIL import ImageChops

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else desk_vm.nexus_paths.runs('aurora_robust')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(desk_vm.nexus_paths.desk_source())
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
SCRIPT = '#!/bin/sh\n/bin/robust-client\nexec /bin/aurora-app calculator\n'
# case: what its connection has to come to (errno 71 EPROTO: a protocol error; the reason of the others is in Aurora's log)
ENDS = {'buffer-side': 'refused errno=71 wl_surface', 'subsurfaces-deep': 'refused errno=71 wl_subcompositor', 'pool-short': 'refused errno=71 wl_buffer',
        'region-long': 'alive', 'types-many': 'alive', 'screenshots': 'alive', 'connections-many': 'alive'}
REASONS = {'regions-many': 'too many regions or MIME types', 'objects-many': 'too many objects', 'surfaces-many': 'too many surfaces', 'pictures-many': 'too large pictures'}
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)


def seen(vm, pattern, after=0, seconds=60):
    """The first match in the log, or None. (DeskVm.wait takes every fault for a failure; here Aurora has one that it handles.)"""
    end = time.time() + seconds
    while time.time() < end and vm.proc.poll() is None:
        log = vm.text(); match = re.search(pattern, log[after:])
        if match: return match
        if 'KERNEL_FAULT' in log or 'ROBUST FAIL' in log: break
        time.sleep(.2)
    return re.search(pattern, vm.text()[after:])


def chord(vm, key): vm.key('meta_l', True); vm.tap(key); vm.key('meta_l', False)


def lock(vm, label):
    """Super+L, a picture of the lock screen, Enter (no password). (the log line of the lock or None, the picture)"""
    mark = len(vm.text()); chord(vm, 'l'); locked = seen(vm, r'AURORA LOCKED reason=shortcut', mark, 20); time.sleep(2); picture = vm.shot(label)
    mark = len(vm.text()); vm.tap('ret'); seen(vm, r'AURORA UNLOCKED user=nexus', mark, 30); time.sleep(1); return locked, picture


stage = WORK / 'stage'; stage.mkdir(parents=True, exist_ok=True); overlay = stage / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'bin/robust-client': OUT / 'aurora_robust_user.elf',
                                    'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/robust.sh\n', 'home/nexus/robust.sh': SCRIPT.encode(),
                                    'home/nexus/.aurora/screen-capture.conf': b'allow=/bin/robust-client\n'})   # it may see the screen, and yet not write it anywhere
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay)
try:
    check('the desktop starts', seen(vm, r'\[64\] AURORA READY', seconds=300))
    end = seen(vm, r'\[64\] ROBUST PASSED (\d+)', seconds=600); log = vm.text()
    answers = re.findall(r'\[64\] ROBUST ANSWER (\S+) ms=(\d+)', log); failed = re.search(r'\[64\] ROBUST FAIL[^\n]*', log)
    check('Aurora lives on and answers another program after each of the cases', end and len(answers) == int(end.group(1)) >= 13, failed and failed.group(0) or answers)
    check('within two seconds', answers and all(int(ms) < 2000 for _, ms in answers), answers)
    ends = {m.group(1): (m.group(2), m.group(3)) for m in re.finditer(r'\[64\] ROBUST CASE (\S+) pid=(\d+) ([^\r\n]*)', log)}
    for case, wanted in ENDS.items(): check('%s: %s' % (case, wanted), ends.get(case, ('', ''))[1].startswith(wanted), ends.get(case))
    for case, why in REASONS.items():
        check('%s: %s' % (case, why), case in ends and re.search(r'AURORA CLIENT REFUSED pid=%s uid=\d+ %s' % (ends[case][0], why), log), re.findall(r'AURORA CLIENT REFUSED[^\n]*', log))
    check('connections-many: a program gets a quarter of its user\'s connections', 'connections-many' in ends and re.search(r'AURORA CLIENTS uid=\d+ pid=%s refused: 64 connections already of this program' % ends['connections-many'][0], log), re.findall(r'AURORA CLIENTS [^\n]*', log))
    check('a screenshot goes into a memfd and not into a pipe', re.search(r'ROBUST FRAME pipe: ERROR[^\n]*memfd', log) and 'ROBUST FRAME memfd: OK' in log, re.findall(r'ROBUST FRAME[^\n]*', log))
    check('a window title stays on its line of the log', 'a title of two lines' in log and not re.search(r'(?m)^\[64\] a title of two lines', log))
    check('what Aurora starts has the usual SIGPIPE', 'ROBUST START sigpipe=default' in log, re.findall(r'ROBUST START[^\n]*', log))
    check('an application opens its window', seen(vm, r'AURORA WINDOW app=nexus\.calculator', seconds=90)); time.sleep(2); vm.shot('window')
    _, before = lock(vm, 'locked')
    mark = len(vm.text()); chord(vm, 'w'); overview = seen(vm, r'AURORA OVERVIEW open windows=[1-9]', mark, 20); time.sleep(1)
    locked, after = lock(vm, 'locked-overview')
    changed = sum(ImageChops.difference(before.convert('L'), after.convert('L')).histogram()[12:]) / (before.width * before.height)
    check('Super+L locks from inside the overview, and its pictures of the windows do not stay on the lock screen', overview and locked and changed < .02, (bool(overview), bool(locked), changed))
    mark = len(vm.text()); vm.type('12'); vm.tap('shift', '8'); vm.type('34'); vm.tap('ret')
    check('the keyboard goes back to the window that had it', seen(vm, r'AURORA CALCULATOR .* = 408\b', mark, 15))
    log = vm.text(); faults = re.findall(r'[^\n]*_FAULT vector=[^\n]*', log)
    check('no other fault', 'KERNEL_FAULT' not in log and len(faults) <= 1, faults)
finally:
    vm.close(); overlay.unlink(missing_ok=True)
bad = [name for name, ok in checks if not ok]
print('%s: %d of %d checks' % ('FAIL' if bad else 'PASS', len(checks) - len(bad), len(checks)), flush=True)
sys.exit(1 if bad else 0)
