"""Power cuts while a core update is installed (nexus-update apply) and while its first boot confirms it.

    python -I tests/test_x64_update_powercut.py WORK --base BASE [--cuts 8] [--seed N] [--smp 2]
                                                [--accel auto|whpx|tcg] [--qmp-port 4692] [--keep]

BASE is an installed ext4 system as for tests/test_x64_update.py (only read: the disk is a qcow2 overlay in WORK, deleted
at the end unless --keep). Every round boots the same disk through UEFI (OVMF, out/nexus64-uefi.img). The guest looks at
what the loader started, then installs the next version, and QEMU is killed at a random moment: between the start of the
installation and a little after its end. A kill also loses what QEMU had not written because the guest never flushed it
(qcow2 metadata), as a disk loses its write cache. After an installation that was complete, every second cut hits the
following boot instead: between the loader's first line and the end of the boot check. The first installation is not cut,
it gives the length.

What must hold after every cut:
  - on the host: ext4check (the journal replayed in memory) finds a consistent volume, in which the default slot and a
    slot on trial are complete (every file as in the slot's signed manifest);
  - the loader finds the slots (its serial line, also in a boot that is cut) and starts the version that ran before or the
    one being installed, nothing else; once `nexus-update apply` has reported success, the new one. Not the factory slot,
    not a rollback: nothing is wrong with these updates;
  - the boot check makes a started trial the default; no kernel fault, no ext4 error.
The loader reads the disk before anything has replayed the journal. "loader" in the output is that state (what the home
blocks say), "disk" the state after the replay: they differ when the cut left /boot/nexus only in the log.
Result: WORK/result.json, serial logs WORK/round*.log. 40 cuts take about 40 minutes with WHPX.
"""
from pathlib import Path
import argparse
import builtins
import hashlib
import json
import random
import re
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import pkg_vm  # noqa: E402

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument('work', type=Path); ap.add_argument('--base', type=Path, required=True)
ap.add_argument('--cuts', type=int, default=8); ap.add_argument('--seed', type=int, default=None)
ap.add_argument('--smp', type=int, default=2); ap.add_argument('--accel', default='auto', choices=('auto', 'whpx', 'tcg'))
ap.add_argument('--qmp-port', type=int, default=4692); ap.add_argument('--keep', action='store_true')
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
OUT = ROOT / 'arch/x86_64/out'
BUNDLER = ROOT / 'arch/x86_64/update_bundle.py'
ext4lib = pkg_vm.ext4lib
seed = args.seed if args.seed is not None else int(time.time())
rng = random.Random(seed)
DISK = WORK / 'disk.qcow2'
results = {'test': 'update-powercut', 'seed': seed, 'rounds': [], 'failures': [], 'passed': False}

HOOK = r'''PATH=/usr/sbin:/usr/bin:/sbin:/bin
arg() { tr ' ' '\n' < /proc/cmdline | sed -n "s/^$1=//p" | tail -1; }
ctl() { sed -n "s/^$1=//p" /boot/nexus/bootctl 2>/dev/null | tail -1; }
slot=$(arg nexus.slot); version=factory; dir=/boot/nexus/slot-$slot
if [ -n "$slot" ] && [ -s "$dir/VERSION" ]; then
    version=$(cat "$dir/VERSION")
    sed -n 's/^File: //p' "$dir/MANIFEST" | while read -r name size sum; do
        [ "$(sha256sum < "$dir/$name" | cut -d' ' -f1)" = "$sum" ] || echo "CUT BROKEN $dir/$name"
    done
    [ "$(sed -n 's/^Version: //p' "$dir/MANIFEST")" = "$version" ] || echo "CUT BROKEN $dir/VERSION"
    [ "$(readlink /proc/1/exe)" = "$dir/init" ] || echo "CUT BROKEN init is $(readlink /proc/1/exe)"
fi
echo "CUT RUNNING slot=${slot:-none} version=$version trial=$(arg nexus.trial | grep . || echo none) rollback=$(arg nexus.rollback | grep . || echo none) now-default=$(ctl default | grep . || echo a) now-trial=$(ctl trial | grep . || echo none)."
rm -rf /var/lib/nexus/update/apply.??????
if wget -q -O /tmp/next.nxu @HOST@/files/next.nxu; then
    sync; start=$(date +%s%N); echo "CUT APPLY START"
    nexus-update apply /tmp/next.nxu > /tmp/apply.out 2>&1; status=$?
    echo "CUT APPLY DONE status=$status ms=$((($(date +%s%N) - start) / 1000000)) $(tail -c 200 /tmp/apply.out | tr '\n' ' ')."
    sleep 20
fi
'''


def bundler(*argv): subprocess.run([sys.executable, '-I', str(BUNDLER), *map(str, argv)], check=True, stdout=subprocess.DEVNULL)


def fail(round_, what):
    results['failures'].append('round %d: %s' % (round_, what)); print('FAIL round %d: %s' % (round_, what), flush=True)


class Volume:
    """The guest's root on the host: Volume(replay=False) is what the UEFI loader can read before the journal is replayed."""
    def __init__(self, replay):
        ext4lib.open = lambda path, mode='rb', *a, **k: pkg_vm.Qcow2View(str(DISK)) if str(path) == str(DISK) else builtins.open(path, mode, *a, **k)
        try:
            self.checker = ext4lib.Checker(str(DISK), replay=replay); self.fs = self.checker.fs
        finally: del ext4lib.open

    def read(self, path):
        try: return pkg_vm.guest_read(self.fs, path)
        except (ValueError, IndexError, OSError) as e: return ('unreadable: %s' % e).encode()

    def control(self):
        text = (self.read('/boot/nexus/bootctl') or b'').decode('utf-8', 'replace')
        found = {k: re.search(r'^%s=(\S*)$' % k, text, re.M) for k in ('default', 'trial')}
        return {k: m.group(1) if m else '' for k, m in found.items()} if text else None

    def version(self, slot): return (self.read('/boot/nexus/slot-%s/VERSION' % slot) or b'factory').decode('utf-8', 'replace').strip()

    def slot_errors(self, slot):
        manifest = self.read('/boot/nexus/slot-%s/MANIFEST' % slot)
        if manifest is None: return [] if self.version(slot) == 'factory' and slot == 'a' else ['slot %s has no manifest' % slot]
        bad = []
        for line in re.findall(r'^File: (.*)$', manifest.decode('utf-8', 'replace'), re.M):
            name, size, digest = line.split(); data = self.read('/boot/nexus/slot-%s/%s' % (slot, name))
            if data is None or len(data) != int(size) or hashlib.sha256(data).hexdigest() != digest:
                bad.append('slot %s: %s is %s' % (slot, name, 'missing' if data is None else 'damaged (%d of %s bytes)' % (len(data), size)))
        return bad

    def text(self):
        c = self.control()
        return 'no slots' if c is None else 'default=%s(%s) trial=%s%s' % (c['default'], self.version(c['default']), c['trial'], '(%s)' % self.version(c['trial']) if c['trial'] in ('a', 'b') else '')

    def close(self): self.fs.close()


def field(line, key): return re.search(r' %s=(\S+)' % key, line).group(1).rstrip('.')   # the last field ends with a full stop


def boot(n, version, cut_boot=None, cut_apply=None):
    """One boot. cut_boot: seconds after the loader's first line, cut_apply: seconds after the installation started (None:
    let it finish). Returns what was seen: running (the CUT RUNNING line), done (the installation reported success), log."""
    server.hook = HOOK.encode()
    vm = pkg_vm.Vm(WORK, WORK / 'stage.qcow2', args.qmp_port, tag='round%03d' % n, accel=args.accel, smp=args.smp, memory='2048',
                   fresh_overlay=(n == 0), overlay_name=DISK.name, uefi=OUT / 'nexus64-uefi.img', hook_port=server.port)
    seen = {'running': None, 'done': None, 'error': None}
    try:
        def wait(pattern, seconds): return vm.wait(pattern, 0, seconds, fail=r'KERNEL_FAULT|\[64\] FAIL|\[EXT4\] ERROR|CUT BROKEN[^\n]*')
        t = time.time(); wait(r'\[uefi\]', 120); first = time.time()
        if cut_boot is not None: time.sleep(max(0, cut_boot))
        else:
            seen['running'] = wait(r'CUT RUNNING[^\n]*\n', 420).group(0).strip(); seen['boot'] = time.time() - first
            wait(r'CUT APPLY START', 120); started = time.time()
            if cut_apply is None: seen['done'] = wait(r'CUT APPLY DONE[^\n]*\n', 240).group(0).strip()
            else: time.sleep(max(0, started + cut_apply - time.time()))
    except (AssertionError, TimeoutError) as e: seen['error'] = str(e)[:300]
    finally:
        if vm.proc.poll() is None: vm.proc.kill()   # the power cut
        vm.proc.wait()
        log = vm.text(); vm.close(keep_overlay=True)
    m = re.search(r'CUT APPLY DONE[^\n]*\n', log); seen['done'] = m.group(0).strip() if m else None
    m = re.search(r'CUT RUNNING[^\n]*\n', log); seen['running'] = m.group(0).strip() if m else None
    seen['log'] = log; return seen


started = time.time(); server = None
print('update power cuts: seed %d, %d cuts' % (seed, args.cuts), flush=True)
try:
    base = args.base.resolve()
    if not base.is_file(): raise SystemExit('no base image ' + str(base))
    if not (OUT / 'nexus64-uefi.img').is_file(): raise SystemExit('build first (out/nexus64-uefi.img)')
    keys = WORK / 'keys'; bundle = WORK / 'next.nxu'
    if not (keys / 'update-key.json').exists(): bundler('keygen', keys)

    def stage(fs):
        pkg_vm.refresh_services(fs)
        pkg_vm.put(fs, '/usr/share/keyrings/nexusos-update.pgp', (keys / 'nexusos-update.pgp').read_bytes())
        pkg_vm.put(fs, '/etc/nexus/update.conf', 'TRIES=4\nAUTO=off\n')
    print('stage overlay: %d blocks' % pkg_vm.edit_overlay(base, WORK / 'stage.qcow2', stage), flush=True)
    server = pkg_vm.HookServer(b'', {}, WORK / 'uploads')
    confirmed, offered, durable = 'factory', None, False   # the version that ran, the one being installed, its installation reported success
    length = boot_length = control = None; cuts = boot_cuts = moved = differ = 0; n = 0; cut_boot_next = False
    while cuts < args.cuts or n == 0:
        version = '2026.12.24.%d' % (n + 1); bundler('build', bundle, '--version', version, '--key', keys / 'update-key.json')
        server.files = {'next.nxu': bundle.read_bytes()}
        kind = 'none' if n == 0 else 'boot' if cut_boot_next else 'apply'
        moment = None if n == 0 else rng.uniform(0, boot_length * 1.05) if kind == 'boot' else rng.uniform(0, length * 1.15 + 0.3)
        seen = boot(n, version, cut_boot=moment if kind == 'boot' else None, cut_apply=moment if kind == 'apply' else None)
        cuts += kind != 'none'; boot_cuts += kind == 'boot'; cut_boot_next = False
        line = seen['running']; ran = None
        if control and '[uefi] no A/B slots' in seen['log']: fail(n, 'the loader found no slots, but the disk has them: ' + after)   # control, after: of the round before
        if line:
            ran = field(line, 'version')
            if ran not in (confirmed, offered): fail(n, 'version %s runs, neither the one before (%s) nor the one installed (%s): %s' % (ran, confirmed, offered, line))
            elif durable and ran != offered: fail(n, 'version %s was installed completely, but %s runs: %s' % (offered, ran, line))
            if field(line, 'rollback') != 'none': fail(n, 'rolled back although nothing is wrong with the update: ' + line)
            if ran != 'factory' and (field(line, 'now-default') != field(line, 'slot') or (field(line, 'trial') != 'none' and field(line, 'now-trial') != 'none')):
                fail(n, 'the boot check did not confirm the running slot: ' + line)
            moved += ran == offered and ran != confirmed
            confirmed, offered, durable = ran, version, bool(seen['done'] and 'status=0' in seen['done'])
            if seen['done'] and not durable: fail(n, seen['done'])
        elif kind != 'boot': fail(n, 'the system did not come up (%s): %s' % (seen['error'], seen['log'][-600:]))
        if line and seen['error']: fail(n, seen['error'])
        for bad in sorted(set(re.findall(r'KERNEL_FAULT[^\n]*|\[EXT4\] ERROR[^\n]*|CUT BROKEN[^\n]*', seen['log'])))[:4]: fail(n, bad)
        if n == 0:
            if not seen['done']: raise SystemExit('the first installation did not finish')
            length = int(field(seen['done'], 'ms')) / 1000; boot_length = seen['boot']
            print('an installation takes %.1f s, a boot %.1f s' % (length, boot_length), flush=True)
        # the disk as the cut left it
        home = Volume(replay=False); before = home.text(); home.close()
        disk = Volume(replay=True); after = disk.text(); errors = disk.checker.run(); control = disk.control()
        for e in errors[:5]: fail(n, 'ext4check: ' + e)
        if control:
            for slot in {control['default'], control['trial']} & {'a', 'b'}:
                for e in disk.slot_errors(slot): fail(n, 'after the cut: ' + e)
        if line and durable and (not control or control['trial'] not in ('a', 'b') or disk.version(control['trial']) != version): fail(n, 'installed completely, but the disk says ' + after)
        replayed = disk.checker.replayed; disk.close(); differ += before != after
        record = {'round': n, 'cut': kind, 'seconds': None if moment is None else round(moment, 2), 'ran': ran, 'installing': version if line else offered,
                  'complete': durable, 'loader': before, 'disk': after, 'replayed': replayed}
        results['rounds'].append(record)
        print('round %2d: ran %-14s %s; replayed %d blocks, loader: %s, disk: %s' % (
            n, ran or '-', 'not cut' if n == 0 else 'cut %.2f s after the %s started%s' % (moment, 'boot' if kind == 'boot' else 'installation of ' + version, ' (it was complete)' if kind == 'apply' and durable else ''),
            replayed, before, after if after != before else 'the same'), flush=True)
        cut_boot_next = kind != 'boot' and durable and rng.random() < 0.5
        n += 1
        if len(results['failures']) > 12: break
    results.update(cuts=cuts, boot_cuts=boot_cuts, new_versions=moved, views_differ=differ)
finally:
    if server: server.close()
    results['seconds'] = round(time.time() - started)
    results['passed'] = bool(results['rounds']) and not results['failures'] and results.get('cuts') == args.cuts
    (WORK / 'result.json').write_text(json.dumps(results, indent=1))
    (WORK / 'next.nxu').unlink(missing_ok=True)
    if not args.keep:
        for name in (DISK.name, 'stage.qcow2'): (WORK / name).unlink(missing_ok=True)
    print('RESULT %s update power cuts: %s cuts (%s of them during a boot), a new version started %s times, the loader\'s view differed from the journal\'s after %s cuts, %d failures, seed %d, %d s' % (
        'PASS' if results['passed'] else 'FAIL', results.get('cuts', 0), results.get('boot_cuts', 0), results.get('new_versions', 0), results.get('views_differ', 0),
        len(results['failures']), seed, results['seconds']), flush=True)
sys.exit(0 if results['passed'] else 1)
