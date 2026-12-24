"""Text Editor (arch/x86_64/aurora_textedit.c): tabs, encodings, line endings, find and replace, driven like a user.

python -I tests/test_aurora_textedit.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

A script opens utf16.txt (UTF-16 LE with BOM, CRLF), latin1.txt (ISO-8859-1) and plain.txt (UTF-8, LF) in three tabs:
  each is detected (encoding, line ends); text typed into the UTF-16 file is saved as UTF-16 LE with CRLF;
  Ctrl+Tab goes to latin1.txt, Ctrl+E switches it to UTF-8, saved: "é" becomes c3 a9;
  plain.txt: Ctrl+L switches to CRLF, Ctrl+R replaces "one" three times, Ctrl+F finds "needle" on line 2, saved;
  Ctrl+T opens a new tab, typed text is saved through the Save As prompt; Ctrl+W on unsaved changes asks first;
then a 40 MiB file is refused and a binary file opens as ISO-8859-1; the bytes are checked with od; no fault.
"""
from pathlib import Path
import os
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
WORK = Path(positional[0]) if positional else nexus_paths.runs('textedit')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else nexus_paths.test_disk()   # a writable copy: staged in place
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


def chord(vm, *keys):
    for k in keys[:-1]: vm.key(k, True)
    vm.tap(keys[-1])
    for k in reversed(keys[:-1]): vm.key(k, False)
    time.sleep(.4)


SCRIPT = r'''#!/bin/sh
A=/bin/aurora-app; T=/home/nexus/text
$A textedit $T/utf16.txt $T/latin1.txt $T/plain.txt
echo "[64] TETEST HEX utf16 $(od -An -tx1 $T/utf16.txt | tr -d ' \n' | cut -c1-24) $(od -An -tx1 $T/utf16.txt | tr -d ' \n' | tail -c 16) $(od -An -tx1 $T/utf16.txt | tr -d ' \n' | grep -o 0d000a00 | wc -l)"
echo "[64] TETEST HEX latin1 $(od -An -tx1 $T/latin1.txt | tr -d ' \n' | cut -c1-40)"
echo "[64] TETEST HEX plain $(od -An -tx1 $T/plain.txt | tr -d ' \n')"
echo "[64] TETEST NEW $(cat $T/new.txt)"
truncate -s 40M $T/big.txt
$A textedit $T/big.txt $T/binary.bin
echo "[64] TETEST DONE"
'''
WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
texts = fx.text_files()
files = {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf',
         'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/text/test.sh\n', 'home/nexus/text/test.sh': SCRIPT.encode(),
         'home/nexus/text/binary.bin': bytes(range(1, 256)) * 4, **{'home/nexus/text/' + k: v for k, v in texts.items()}}
overlay_stage.stage(DISK, overlay, files)
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay)
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    vm.wait(r'AURORA WINDOW app=nexus.textedit', seconds=60, fail=None); time.sleep(2)
    log = vm.text()
    opened = re.findall(r'AURORA TEXTEDIT OPENED tab=(\d) tabs=\d path=\S+/(\S+) encoding=(.+?) eol=(\S+) lines=(\d+)', log)
    kinds = {name: (enc, eol) for _, name, enc, eol, _ in opened}
    check('three tabs: UTF-16 LE + CRLF, ISO-8859-1 + LF, UTF-8 + LF detected', kinds.get('utf16.txt') == ('UTF-16 LE', 'CRLF') and kinds.get('latin1.txt') == ('ISO-8859-1', 'LF') and kinds.get('plain.txt') == ('UTF-8', 'LF'), opened)
    chord(vm, 'ctrl', 'end'); vm.type(' Ende'); time.sleep(.3); vm.shot('utf16-tab')
    mark = len(vm.text()); chord(vm, 'ctrl', 's')
    s1 = seen(vm, r'AURORA TEXTEDIT SAVED path=/home/nexus/text/utf16.txt encoding=UTF-16 LE eol=CRLF', mark, 20)
    check('the UTF-16 file is saved as UTF-16 LE with CRLF', s1, s1 and s1.group(0))
    mark = len(vm.text()); chord(vm, 'ctrl', 'tab'); t2 = seen(vm, r'AURORA TEXTEDIT TAB 2 of 3 latin1.txt', mark, 10)
    chord(vm, 'ctrl', 'e'); enc = seen(vm, r'AURORA TEXTEDIT ENCODING UTF-8\n', mark, 10)
    chord(vm, 'ctrl', 's'); s2 = seen(vm, r'AURORA TEXTEDIT SAVED path=/home/nexus/text/latin1.txt encoding=UTF-8 eol=LF', mark, 20)
    check('Ctrl+Tab, Ctrl+E: latin1.txt saved as UTF-8', t2 and enc and s2, (bool(t2), bool(enc), bool(s2)))
    mark = len(vm.text()); chord(vm, 'ctrl', 'tab'); t3 = seen(vm, r'AURORA TEXTEDIT TAB 3 of 3 plain.txt', mark, 10)
    chord(vm, 'ctrl', 'l'); eol = seen(vm, r'AURORA TEXTEDIT EOL CRLF', mark, 10)
    chord(vm, 'ctrl', 'r'); vm.type('one'); vm.tap('ret'); time.sleep(.3); vm.type('four'); vm.tap('ret')
    rep = seen(vm, r'AURORA TEXTEDIT REPLACED count=(\d+)', mark, 10)
    chord(vm, 'ctrl', 'home'); chord(vm, 'ctrl', 'f'); vm.type('needle'); vm.tap('ret')
    fnd = seen(vm, r'AURORA TEXTEDIT FOUND at=(\d+) line=(\d+)', mark, 10)
    chord(vm, 'ctrl', 's'); s3 = seen(vm, r'AURORA TEXTEDIT SAVED path=/home/nexus/text/plain.txt encoding=UTF-8 eol=CRLF', mark, 20)
    check('plain.txt: CRLF, 3 replacements, "needle" found on line 2, saved', t3 and eol and rep and rep.group(1) == '3' and fnd and fnd.group(2) == '2' and s3,
          (bool(t3), bool(eol), rep and rep.group(0), fnd and fnd.group(0), bool(s3)))
    mark = len(vm.text()); chord(vm, 'ctrl', 't'); nt = seen(vm, r'AURORA TEXTEDIT OPENED tab=4 tabs=4 path=-', mark, 10)
    vm.type('brand new'); chord(vm, 'ctrl', 's'); time.sleep(.5)
    for _ in range(40): vm.tap('backspace')
    vm.type('/home/nexus/text/new.txt'); vm.tap('ret')
    s4 = seen(vm, r'AURORA TEXTEDIT SAVED path=/home/nexus/text/new.txt', mark, 20)
    check('Ctrl+T, typing, Save As: a new file', nt and s4, (bool(nt), bool(s4)))
    vm.type('x'); mark = len(vm.text()); chord(vm, 'ctrl', 'w'); early = seen(vm, r'AURORA TEXTEDIT CLOSED', mark, 2)
    chord(vm, 'ctrl', 'w'); closed = seen(vm, r'AURORA TEXTEDIT CLOSED tabs=3', mark, 10)
    check('Ctrl+W on unsaved changes asks first, the second one discards', closed and not early, (bool(early), bool(closed)))
    vm.shot('tabs')
    for _ in range(3): chord(vm, 'ctrl', 'w'); time.sleep(.5)
    hexes = {k: v for k, v in re.findall(r'TETEST HEX (\w+) ([^\n]*)', vm.wait(r'TETEST NEW[^\n]*', seconds=30, fail=None) and vm.text() or '')}
    u16 = hexes.get('utf16', '')
    parts = u16.split()
    check('the bytes: UTF-16 LE BOM, the typed " Ende" and the 3 CRLF kept', len(parts) == 3 and parts[0].startswith('fffe48006100') and parts[1] == '45006e0064006500' and parts[2] == '3', u16)
    check('the bytes: latin1.txt is now UTF-8 ("café" = 63 61 66 c3 a9)', hexes.get('latin1', '').startswith('636166c3a9'), hexes.get('latin1'))
    pl = hexes.get('plain', '')
    check('the bytes: plain.txt has CRLF and "four" three times', pl.count('0d0a') >= 2 and pl.count('666f7572') == 3 and '6f6e65' not in pl, pl[:120])
    nw = re.search(r'TETEST NEW ([^\n]*)', vm.text())
    check('new.txt holds the typed text', nw and nw.group(1).strip() == 'brand new', nw and nw.group(0))
    w2 = vm.wait(r'AURORA TEXTEDIT OPENED tab=\d tabs=\d path=/home/nexus/text/binary.bin encoding=ISO-8859-1', seconds=60, fail=None)
    log = vm.text()
    big = re.search(r'TEXTEDIT OPENED[^\n]*big.txt', log)
    check('a 40 MiB file is refused, a binary file opens as ISO-8859-1', w2 and not big, (bool(w2), bool(big)))
    time.sleep(1); chord(vm, 'ctrl', 'w'); done = seen(vm, r'TETEST DONE', 0, 30)
    log = vm.text()
    check('no kernel or user fault', done and 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
