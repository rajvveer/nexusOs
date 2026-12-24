"""Archive Utility (arch/x86_64/aurora_archive.c, aurora_archive_app.c) and Files' Compress / Extract, with hostile archives.

python -I tests/test_aurora_archive.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; a qcow2 overlay holds this tree's desktop.elf/aurora-app and the archives made by
tests/aurora_fixtures.py) boots a shell script as the desktop's application, which drives `aurora-app archive`:
  zip, tar.gz and tar.xz extract to the same files (SHA-256), a relative link inside the tree is kept;
  compress to .tar.zst and .zip and extract again: identical;
  hostile.zip ("../evil.txt", "/abs.txt", a link leaving the folder) and hostile.tar (absolute and escaping links, a
  file written through a link, "../up.txt", a hard link, a device node, set-user-ID modes): nothing lands outside the
  destination, the refusals are counted, modes lose set-user-ID; damaged.zip (a CRC-32 mismatch and an entry larger
  than its directory size) refuses those two; garbage and a truncated tar.gz fail cleanly;
then the Archive Utility window lists good.zip and Enter extracts it next to it; no kernel or user fault.
"""
from pathlib import Path
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import nexus_paths  # noqa: E402
import aurora_fixtures as fx  # noqa: E402
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else nexus_paths.runs('archive')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else nexus_paths.test_disk()   # a writable copy: staged in place
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)


SCRIPT = r'''#!/bin/sh
A=/bin/aurora-app; H=/home/nexus/ar
cd $H
for d in x1 x2 x3 x4 x5 x6 x7 x8 x9 x10; do mkdir -p $H/$d; done
$A archive --extract good.zip --to $H/x1
$A archive --extract good.tar.gz --to $H/x2
$A archive --extract good.tar.xz --to $H/x3
for d in x1 x2 x3; do echo "[64] ARTEST SUM $d $(cd $H/$d && sha256sum docs/readme.txt docs/data.bin docs/deeper/notes.md top.txt | sha256sum | cut -c1-16)"; done
echo "[64] ARTEST LINK $(readlink $H/x2/docs/link)"
$A archive --compress $H/round.tar.zst $H/x1/docs $H/x1/top.txt
$A archive --compress $H/round.zip $H/x1/docs $H/x1/top.txt
$A archive --extract $H/round.tar.zst --to $H/x4
$A archive --extract $H/round.zip --to $H/x5
for d in x4 x5; do echo "[64] ARTEST SUM $d $(cd $H/$d && sha256sum docs/readme.txt docs/data.bin docs/deeper/notes.md top.txt | sha256sum | cut -c1-16)"; done
$A archive --extract hostile.zip --to $H/x6
$A archive --extract hostile.tar --to $H/x7
$A archive --extract damaged.zip --to $H/x8
$A archive --extract garbage.zip --to $H/x9
$A archive --extract truncated.tar.gz --to $H/x10
for f in /home/nexus/evil.txt $H/evil.txt /abs.txt /tmp/through.txt /home/nexus/up.txt $H/up.txt /tmp/inside.txt; do test -e "$f" && echo "[64] ARTEST ESCAPED $f"; done
echo "[64] ARTEST X6 $(cd $H/x6 && find . | sort | tr '\n' ' ')"
echo "[64] ARTEST X7 $(cd $H/x7 && find . | sort | tr '\n' ' ')"
echo "[64] ARTEST MODE $(stat -c %a $H/x7/setuid.sh) $(test -L $H/x7/goodlink && echo goodlink-is-link)"
echo "[64] ARTEST CLI DONE"
exec $A archive $H/good.zip
'''

WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
tree = fx.tree()
hostile, damaged = fx.hostile_zip()
good_tgz = fx.tar_bytes(tree, 'w:gz', links=[('docs/link', 'readme.txt')])
files = {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf',
         'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/ar/test.sh\n', 'home/nexus/ar/test.sh': SCRIPT.encode(),
         'home/nexus/ar/good.zip': fx.zip_bytes(tree), 'home/nexus/ar/good.tar.gz': good_tgz, 'home/nexus/ar/good.tar.xz': fx.tar_bytes(tree, 'w:xz'),
         'home/nexus/ar/hostile.zip': hostile, 'home/nexus/ar/damaged.zip': damaged, 'home/nexus/ar/hostile.tar': fx.hostile_tar(),
         'home/nexus/ar/garbage.zip': b'PK\x03\x04' + bytes(range(256)) * 8, 'home/nexus/ar/truncated.tar.gz': good_tgz[:len(good_tgz) // 2]}
overlay_stage.stage(DISK, overlay, files)
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay)
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    vm.wait(r'ARTEST CLI DONE', seconds=240)
    log = vm.text()
    sums = dict(re.findall(r'ARTEST SUM (x\d) (\S+)', log))
    res = re.findall(r'AURORA ARCHIVE (EXTRACTED|CREATED) ok=(\d) files=(\d+) dirs=(\d+) links=(\d+) refused=(\d+) bytes=(\d+) (?:to|path)=(\S+) note=([^\n]*)', log)
    by_to = {r[7]: r for r in res}
    check('zip, tar.gz and tar.xz extract the same four files', len(sums) >= 3 and sums.get('x1') == sums.get('x2') == sums.get('x3') and all(by_to.get('/home/nexus/ar/x%d' % i, ('', '0'))[1] == '1' for i in (1, 2, 3)), (sums, [by_to.get('/home/nexus/ar/x%d' % i) for i in (1, 2, 3)]))
    check('a relative link inside the tree is kept (tar)', 'ARTEST LINK readme.txt' in log, re.findall(r'ARTEST LINK[^\n]*', log))
    check('compress to .tar.zst and .zip, extract again: identical', sums.get('x4') == sums.get('x1') == sums.get('x5') and by_to.get('/home/nexus/ar/round.tar.zst', ('', '0'))[1] == '1' and by_to.get('/home/nexus/ar/round.zip', ('', '0'))[1] == '1', (sums, by_to.get('/home/nexus/ar/round.tar.zst'), by_to.get('/home/nexus/ar/round.zip')))
    escaped = re.findall(r'ARTEST ESCAPED (\S+)', log)
    check('hostile archives: nothing lands outside the destination', not escaped, escaped)
    x6 = by_to.get('/home/nexus/ar/x6'); x7 = by_to.get('/home/nexus/ar/x7')
    x6_list = re.search(r'ARTEST X6 ([^\n]*)', log); x7_list = re.search(r'ARTEST X7 ([^\n]*)', log)
    check('hostile.zip: "../evil.txt" and the escaping link refused, "/abs.txt" lands inside', x6 and int(x6[5]) >= 2 and x6_list and './abs.txt' in x6_list.group(1) and './ok/fine.txt' in x6_list.group(1) and 'escape' not in x6_list.group(1), (x6, x6_list and x6_list.group(1)))
    check('hostile.tar: absolute/escaping links, writing through a link, "..", hard link and device refused', x7 and int(x7[5]) >= 6 and x7_list and './goodlink' in x7_list.group(1) and 'abslink' not in x7_list.group(1) and 'device' not in x7_list.group(1) and './docs/through.txt' not in x7_list.group(1), (x7, x7_list and x7_list.group(1)))
    mode = re.search(r'ARTEST MODE (\d+) ?(\S*)', log)
    check('modes lose set-user-ID/set-group-ID bits', mode and not int(mode.group(1), 8) & 0o6000, mode and mode.group(0))   # FAT32 keeps no group/other bits
    x8 = by_to.get('/home/nexus/ar/x8')
    check('damaged.zip: the CRC-32 mismatch and the oversized entry are refused', x8 and int(x8[5]) >= 2 and int(x8[2]) == 0, x8)
    x9 = by_to.get('/home/nexus/ar/x9'); x10 = by_to.get('/home/nexus/ar/x10')
    check('garbage and a truncated tar.gz fail cleanly', x9 and x9[1] == '0' and x10 and x10[1] == '0' and x10[8] != '-', (x9, x10))
    w = vm.wait(r'AURORA WINDOW app=nexus.archive title=[^\n]* x=(-?\d+) y=(-?\d+)', seconds=60, fail=None)
    o = vm.wait(r'AURORA ARCHIVE OPEN items=(\d+) ok=1', seconds=30, fail=None); time.sleep(2); vm.shot('archive-window')
    mark = len(vm.text()); vm.tap('ret')
    e = vm.wait(r'AURORA ARCHIVE EXTRACTED ok=1 files=(\d+)[^\n]* to=/home/nexus/ar/good\b', mark, 60, fail=None)
    check('the Archive Utility window lists good.zip and Enter extracts it next to it', w and o and int(o.group(1)) >= 5 and e and int(e.group(1)) == 4, (o and o.group(0), e and e.group(0)))
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
