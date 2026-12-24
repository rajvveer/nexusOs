"""A NexusOS update the way the user does it: Software > Updates on a UEFI computer, from "Check for updates" to the restart.

    python -I tests/test_x64_update_ui.py WORK --base BASE [--accel auto|whpx|tcg] [--qmp-port 4679]

BASE: an installed system, as for test_x64_update.py; WORK/stage.qcow2 over it gets this tree's system files, this run's
update signing key and a desktop session. The update server on the host (update_server.py) offers version V.2 (V: the one in
arch/x86_64/RELEASE): this build's own kernel, Aurora and loader in a bundle.
  boot 1  Software shows V; Check for updates finds V.2 (the Debian servers are not reachable here, which must not spoil
          it); Download with the password; the desktop says that the update is ready; Install and restart: the computer
          restarts by itself.
  boot 2  slot b runs; the desktop says that NexusOS was updated; Software shows V.2 as the newest version. The guest hook
          then writes other states, to see the card (and the notice) for a version that did not start, the cards for a
          refused download and for a computer without update slots.
Pictures WORK/*.png, result WORK/result.json.
"""
from pathlib import Path
import argparse
import json
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import pkg_vm  # noqa: E402
import update_server  # noqa: E402

ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path); ap.add_argument('--base', type=Path, required=True)
ap.add_argument('--accel', default='auto', choices=('auto', 'whpx', 'tcg')); ap.add_argument('--qmp-port', type=int, default=4679)
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True); OUT = ROOT / 'arch/x86_64/out'
V = (ROOT / 'arch/x86_64/RELEASE').read_text().strip(); NEW = V + '.2'; NOTES = ['The desktop starts faster.', 'Printers on the network are found again after the computer slept.']
results = {'test': 'update-ui', 'checks': [], 'passed': False}


def check(name, ok, detail=''):
    results['checks'].append({'check': name, 'ok': bool(ok), 'detail': str(detail)[:800]})
    print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True); return ok


HOOK = '''PATH=/usr/sbin:/usr/bin:/sbin:/bin; H=@HOST@; S=/var/lib/nexus/update/state
gate() { i=0; while ! wget -q -O /dev/null "$H/gate/$1" 2>/dev/null; do i=$((i + 1)); [ $i -gt 1800 ] && return 1; sleep 1; done; }
put() { printf "$1" > $S.new; mv -f $S.new $S; echo "UPUI state $2"; }
grep -q nexus.slot=b /proc/cmdline || { gate restart; exit 0; }   # never opened: boot 1 ends with the restart of the computer
gate rolled-back; put 'Status: rolled-back\\nRunning: @V@\\nVersion: @NEW@\\nLast: rolled-back @NEW@ slot=a nonce=0\\nSize: 6400000\\nNotes: The desktop starts faster.\\n' rolled-back
gate refused; put 'Status: available\\nRunning: @V@\\nVersion: @NEW@\\nSize: 6400000\\nError: 6 refused: the update on the server is not the one that was signed (SHA-256)\\nNotes: The desktop starts faster.\\n' refused
gate unsupported; put 'Status: unsupported\\nRunning: @V@\\nReason: this computer did not start through UEFI: only the UEFI loader has the two update slots, so this installation cannot take core updates this way\\n' unsupported
gate end
'''.replace('@V@', NEW).replace('@NEW@', V + '.3')   # boot 2 runs NEW


class Desk:
    def __init__(self, vm): self.vm, self.mark, self.win = vm, 0, (0, 0)
    def wait(self, pattern, seconds=60):
        end = time.time() + seconds
        while True:
            m = None
            for m in re.finditer(pattern, self.vm.text()[self.mark:]): pass
            if m or time.time() > end or self.vm.proc.poll() is not None: return m
            time.sleep(0.3)
    def here(self): self.mark = len(self.vm.text())
    def control(self, name, seconds=30):   # the newest place of a control that is there
        m = self.wait(r'\[64\] SOFTWARE UI [^\n]*\b%s=([1-9]\d*),(\d+)' % name, seconds); return m and (int(m.group(1)), int(m.group(2)))
    def press(self, name):
        at = self.control(name)
        if not at: return False
        self.here(); self.vm.click(self.win[0] + at[0], self.win[1] + at[1]); time.sleep(0.8); return True
    def software(self):
        self.here(); self.vm.point(960, 540); self.vm.key('ctrl', True); self.vm.tap('spc'); self.vm.key('ctrl', False); time.sleep(1.5); self.vm.type('software'); time.sleep(1.5); self.vm.tap('ret')
        m = self.wait(r'AURORA (?:WINDOW|TITLE) app=(\S*) title=Software x=(-?\d+) y=(-?\d+)', 60)
        if not m: raise SystemExit('no Software window')
        self.win = (int(m.group(2)), int(m.group(3))); time.sleep(2); at = self.control('tab2'); self.vm.click(self.win[0] + at[0], self.win[1] + at[1]); time.sleep(1.5)
    def core(self, status, seconds=60): return self.wait(r'\[64\] SOFTWARE CORE status=%d activity=0 [^\n]*' % status, seconds)
    def password(self, op):
        ask = self.wait(r'\[64\] SOFTWARE ASK op=%s' % op, 20); time.sleep(0.8); self.vm.shot('ask-' + op); self.vm.type(pkg_vm.TEST_PASSWORD); self.vm.tap('ret'); return ask


started = time.time(); server = updates = vm = None
try:
    base = args.base.resolve(); esp = OUT / 'nexus64-uefi.img'
    if not base.is_file() or not esp.is_file(): raise SystemExit('no base image, or not built (out/nexus64-uefi.img)')
    pgp = update_server.load('update_ui_pgp', ROOT / 'tests/pgp_sign.py'); key = pgp.TestKey.generate('Update test <u@test.invalid>'); nxu = WORK / 'new.nxu'
    update_server.TOOL.build(nxu, NEW, [('kernel.bin', (OUT / 'kernel.bin').read_bytes()), ('init', (OUT / 'desktop.elf').read_bytes()), ('BOOTX64.EFI', (OUT / 'BOOTX64.EFI').read_bytes())], key.detach_sign)
    bundle = nxu.read_bytes(); name = 'nexusos-%s.nxu' % NEW; index = update_server.TOOL.index_text('stable', NEW, update_server.DAY2, name, bundle, NOTES)
    updates = update_server.UpdateServer({'good': ({update_server.INDEX: index, update_server.INDEX + '.sig': key.detach_sign(index), name: bundle}, None)})
    server = pkg_vm.HookServer(HOOK, {}, WORK / 'uploads')   # no archive behind it: apt gets errors

    def stage(fs):
        pkg_vm.refresh_services(fs); pkg_vm.put(fs, '/nexus/desktop.args', '--aurora\n/usr/lib/nexus/tests/svctest-wait\n')
        pkg_vm.put(fs, '/usr/share/keyrings/nexusos-update.pgp', key.public_packets()); pkg_vm.put(fs, '/etc/nexus/update.conf', 'SOURCE=http://10.0.2.2:%d/good\n' % updates.port)
        pkg_vm.put(fs, '/etc/apt/apt.conf.d/99nexus-test-proxy', 'Acquire::http::Proxy "http://10.0.2.2:%d/";\nAcquire::Retries "0";\n' % server.port)
    print('stage overlay: %d blocks' % pkg_vm.edit_overlay(base, WORK / 'stage.qcow2', stage), flush=True)
    boot = lambda n: pkg_vm.Vm(WORK, WORK / 'stage.qcow2', args.qmp_port, tag='ui%d' % n, accel=args.accel, smp=4, memory='2048', fresh_overlay=n == 1, overlay_name='boot.qcow2', uefi=esp, hook_port=server.port)
    # ---- boot 1: check, download, install and restart
    vm = boot(1); d = Desk(vm); check('boot 1: signed in', *pkg_vm.greeter_login(vm)); time.sleep(4); d.software()
    m = d.core(0, 20); check('Software shows this version, nobody asked yet', m and 'running=%s ' % V in m.group(0), m); vm.shot('card-never-asked')
    check('Check for updates', d.press('check') and d.password('update'))
    done = d.wait(r'\[64\] SOFTWARE JOB done op=update status=(\d+)', 300); m = d.core(2, 30); time.sleep(1); vm.shot('card-available')
    check('the new version is found although the Debian servers do not answer', done and m and 'version=%s ' % NEW in m.group(0), (done and done.group(0), m and m.group(0)))
    check('Download asks for the password', d.press('core') and d.password('system-download'))
    done = d.wait(r'\[64\] SOFTWARE JOB done op=system-download status=(\d+)', 300); m = d.core(3, 30)
    check('it is downloaded and ready', done and done.group(1) == '0' and m, (done and done.group(0), vm.text()[-1500:])); time.sleep(1); vm.shot('card-ready')
    m = d.wait(r'\[64\] AURORA UPDATE NOTICE ready %s [^\n]*' % re.escape(NEW), 60); time.sleep(1); vm.shot('notice-ready'); check('the desktop tells it', m, re.findall(r'AURORA UPDATE NOTICE[^\n]*', vm.text()))
    check('Install and restart asks for the password', d.press('core') and d.password('system-upgrade'))
    vm.exited(240); log = vm.text(); check('the computer restarts by itself', vm.proc.poll() is not None and re.search(r'SOFTWARE JOB start op=system-upgrade', log), log[-800:])
    check('boot 1: no kernel fault', 'KERNEL_FAULT' not in log, re.findall(r'.*KERNEL_FAULT.*', log)[:2]); vm.close(keep_overlay=True); vm = None
    # ---- boot 2: the new version
    vm = boot(2); d = Desk(vm); check('boot 2: signed in', *pkg_vm.greeter_login(vm)); log = vm.text()
    check('slot b was started on trial, with its own kernel and Aurora', '[uefi] A/B trial slot=b attempt=1' in log and '[uefi] A/B kernel from slot=b' in log and 'INIT from the booted slot' in log)
    m = d.wait(r'\[64\] AURORA UPDATE NOTICE updated %s [^\n]*' % re.escape(NEW), 90); time.sleep(1); vm.shot('notice-updated'); check('the desktop says that NexusOS was updated', m, re.findall(r'AURORA UPDATE NOTICE[^\n]*', vm.text()))
    d.software(); m = d.core(1, 30); time.sleep(1); vm.shot('card-current'); check('Software shows the new version as the newest', m and 'running=%s ' % NEW in m.group(0), m)
    for gate, status in (('rolled-back', 5), ('refused', 2), ('unsupported', 6)):
        d.here(); server.open_gate(gate); m = d.core(status, 60); time.sleep(1); vm.shot('card-' + gate); check('card: ' + gate, m, vm.text()[-400:])
        if gate == 'rolled-back':
            m = d.wait(r'\[64\] AURORA UPDATE NOTICE rolled-back %s [^\n]*' % re.escape(V + '.3'), 60); time.sleep(1); vm.shot('notice-rolled-back')
            check('the desktop says that the update did not start', m and 'runs %s again' % NEW in m.group(0), re.findall(r'AURORA UPDATE NOTICE[^\n]*', vm.text()))
    d.here(); vm.key('alt', True); vm.tap('f4'); vm.key('alt', False); d.wait(r'\[64\] SOFTWARE CLOSED', 30)
    server.open_gate('end'); vm.exited(180); check('boot 2: no kernel fault', 'KERNEL_FAULT' not in vm.text(), re.findall(r'.*KERNEL_FAULT.*', vm.text())[:2])
finally:
    if vm: vm.close(keep_overlay=True)
    for s in (server, updates):
        if s: s.close()
    results['seconds'] = round(time.time() - started); results['passed'] = bool(results['checks']) and all(c['ok'] for c in results['checks'])
    (WORK / 'result.json').write_text(json.dumps(results, indent=1))
    for name in ('boot.qcow2', 'stage.qcow2', 'new.nxu'): (WORK / name).unlink(missing_ok=True)
    print('RESULT', 'PASS' if results['passed'] else 'FAIL', '%d checks' % len(results['checks']), flush=True)
sys.exit(0 if results['passed'] else 1)
