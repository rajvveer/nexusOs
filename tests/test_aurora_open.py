"""What opens what (arch/x86_64/aurora_launch.c, aurora_mime.c): `aurora-app open` (xdg-open for local files) and Files.

python -I tests/test_aurora_open.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; FFmpeg and Poppler from media_install.py) boots a script that opens one file of each kind:
  a picture -> Photos, a PDF -> Preview, a sound -> Media Player, a text -> Notes, a folder -> Files;
  with Notes chosen for pictures in ~/.config/mimeapps.list (System Settings > Default Apps) the picture goes to Notes;
  in Files, typing the first letters of doc.pdf and Enter opens it in Preview;
no kernel or user fault.
"""
from pathlib import Path
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import aurora_fixtures as fx  # noqa: E402
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else desk_vm.nexus_paths.runs('open')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(desk_vm.nexus_paths.desk_source())
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


SCRIPT = r'''#!/bin/sh
A=/bin/aurora-app; P=/home/nexus/kinds
for f in red.png doc.pdf tone.wav readme.txt folder; do echo "[64] OPTEST $f"; $A open $P/$f; sleep 4; pkill -x aurora-app; sleep 1; done
mkdir -p /home/nexus/.config; printf '[Default Applications]\nimage/png=nexus-notes.desktop\n' > /home/nexus/.config/mimeapps.list
echo "[64] OPTEST chosen"; $A open $P/red.png; sleep 4; pkill -x aurora-app; sleep 1
rm /home/nexus/.config/mimeapps.list
echo "[64] OPTEST files"; $A files $P
echo "[64] OPTEST DONE"
'''
WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
P = 'home/nexus/kinds/'
overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf',
                                    'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/optest.sh\n', 'home/nexus/optest.sh': SCRIPT.encode(),
                                    P + 'red.png': fx.png(300, 200, (230, 20, 20)), P + 'doc.pdf': fx.pdf([(1, 0, 0)]), P + 'tone.wav': fx.wav(3, 440),
                                    P + 'readme.txt': b'read me\n', P + 'folder/a.txt': b'first\n'})
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay)
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    for name, app in (('red.png', 'photos'), ('doc.pdf', 'preview'), ('tone.wav', 'player'), ('readme.txt', 'notes'), ('folder', 'files'), ('chosen', 'notes')):
        s = vm.wait(r'OPTEST %s\r?\n' % re.escape(name), seconds=60, fail=None); mark = s.end()
        w = seen(vm, r'AURORA WINDOW app=(\S+) title=([^\n]*) x=', mark, 12); time.sleep(1.2); vm.shot(name.replace('.', '-'))
        check('%s opens in %s%s' % ('a picture' if name == 'chosen' else name, app, ' when the user chose it for pictures' if name == 'chosen' else ''), w and w.group(1) == 'nexus.' + app, w and w.group(0))
    s = vm.wait(r'OPTEST files\r?\n', seconds=60, fail=None); seen(vm, r'AURORA WINDOW app=nexus.files', s.end(), 30); time.sleep(2)
    mark = len(vm.text()); vm.type('doc'); time.sleep(.4); vm.tap('ret')
    w = seen(vm, r'AURORA WINDOW app=nexus.preview title=doc.pdf', mark, 30); time.sleep(1); vm.shot('from-files')
    check('Files: "doc" and Enter open doc.pdf in Preview', w, re.findall(r'AURORA (?:OPEN|WINDOW)[^\n]*', vm.text()[mark:])[-3:])
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
