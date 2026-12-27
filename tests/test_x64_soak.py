"""Desktop soak (stab3, wave 3): hours of real applications on the Aurora desktop with suspend/resume and network loss.

    python -I tests/test_x64_soak.py WORK [--hours 8] [--cycle 15] [--smp 4] [--memory 2048] [--kernel release|debug]
           [--disk DESKTOP.img] [--suspend-every 30] [--net-every 20] [--qmp-port 4860] [--accel whpx|tcg]
           [--program soak|stressng] [--stress-seconds 20]
    python -I tests/test_x64_soak.py WORK --judge     # no VM: the verdict on a run that was cut short (the PC went down, the
                                                      # script was stopped), from WORK/serial.log and WORK/progress.json
--program stressng runs tests/soak/stressng.sh instead: Debian's stress-ng 0.19.02 (+ the libraries the desktop disk lacks,
pinned in arch/x86_64/fuzz-lock.json, cache nexus_paths fuzz) through every stressor of 13 classes (--seq 4 --verify), the
same pass rules (no suspend / network cycles unless asked).

The read-only desktop disk (--disk, default nexus_paths NEXUS_DESK_SOURCE: Chrome, Firefox, Wine + Xwayland) is
booted through a qcow2 overlay in WORK (x64_overlay.py: nothing multi-GB is copied) with this tree's Aurora
(out/desktop.elf as /sbin/init, aurora-app) and tests/soak/ (soak.sh as the session program, its pages). soak.sh
cycles Chrome (fresh profile, WebM record/playback + WebAudio, canvas/DOM/worker churn, IndexedDB), Firefox (fresh
profile), Wine Notepad, a verified 3x32 MiB copy loop, a bash/coreutils "build" over 600 files, aurora-app open/close
loops and /dev/shm memory pressure, and prints a heartbeat every minute and the kernel-memory counters of /proc/meminfo
after every cycle with everything closed. The host puts the machine to sleep every --suspend-every minutes through
Aurora's sleep key (QMP, S3) and wakes it with system_wakeup, and takes the e1000e link down for 60 s every --net-every.
PASS: no KERNEL_FAULT in kernel mode, no "!KR:", no kguard oops, no panic ("[64] FAIL"), no WATCHDOG report, no crash of a
system process (Aurora/init, nexusd, notify/logind/portal daemons), no heartbeat gap over 5 minutes outside a sleep,
every copy verified, every sleep woke ("PM: woke from S3"), and no growth of kernel memory: Slab + PageTables +
KernelStack of the last quiet sample within max(16 MiB, 10 %) of the first quiet sample after hour 1 (the growth per cycle is
printed too: a slow leak stays under that limit for hours). With --kernel debug every KDEBUG BUG and KMEMLEAK report counts.
Application crashes (Chrome renderers, Firefox, Wine) are counted and listed, not failed. WORK/soak.json has every number.
A short form of about 5 minutes, one cycle: --hours 0.05 --cycle 1 --suspend-every 1.5 --net-every 1."""
from pathlib import Path
import argparse, json, re, socket, subprocess, sys, time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests')); import nexus_paths  # noqa: E402
import x64_overlay  # noqa: E402
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
CPU = 'qemu64,+rdrand,+ssse3,+sse4.1,+sse4.2,+popcnt,+aes,+pclmulqdq,+xsave,+avx,+avx2,+fma,+f16c,+bmi1,+bmi2,+movbe,+abm,+smep,+smap'
ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path, nargs='?', default=nexus_paths.runs('native64-soak'))
ap.add_argument('--hours', type=float, default=8); ap.add_argument('--cycle', type=int, default=15)
ap.add_argument('--smp', type=int, default=4); ap.add_argument('--memory', default='2048')
ap.add_argument('--kernel', default='release', choices=('release', 'debug'))
ap.add_argument('--disk', type=Path, default=None)
ap.add_argument('--suspend-every', type=float, default=30); ap.add_argument('--net-every', type=float, default=20)
ap.add_argument('--qmp-port', type=int, default=4860); ap.add_argument('--accel', default='whpx', choices=('whpx', 'tcg'))
ap.add_argument('--program', default='soak', choices=('soak', 'stressng')); ap.add_argument('--stress-seconds', type=int, default=20)
ap.add_argument('--stage-only', action='store_true', help='make the overlay and stop (no VM)')
ap.add_argument('--judge', action='store_true', help='only the verdict on a run that was cut short (no VM)')
ap.add_argument('--marker', type=Path, default=None, help='one-line file (start, expected end, QEMU PID) while the VM runs; '
                'other measurements on the host check for it')
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
BASE = nexus_paths.refuse_user_disk((args.disk or nexus_paths.desk_source()).resolve())
IMAGE = OUT / ('nexus64-debug.img' if args.kernel == 'debug' else 'nexus64.img')
SYSTEM = ('init', 'desktop.elf', 'nexusd', 'nexus-notifyd', 'nexus_notifyd', 'nexus-logind', 'nexus_logind', 'nexus-portal', 'nexus_portal',
          'aurora-a11y-bridge', 'Xwayland', 'dbus-daemon')


class Qmp:
    def __init__(self, port):
        for _ in range(120):
            try: self.s = socket.create_connection(('127.0.0.1', port), timeout=10); break
            except OSError: time.sleep(.5)
        else: raise RuntimeError('no QMP')
        self.f = self.s.makefile('rb'); self.read(); self.cmd('qmp_capabilities')
    def read(self):
        while True:
            m = json.loads(self.f.readline())
            if 'event' not in m: return m
    def cmd(self, name, arguments=None):
        self.s.sendall((json.dumps({'execute': name, **({'arguments': arguments} if arguments else {})}) + '\n').encode()); return self.read()


def stress_files(folder):
    """stress-ng and the libraries the desktop disk lacks, from the pinned debs (symlinks become copies: FAT)."""
    import hashlib, io, tarfile, urllib.request
    lock = json.loads((ROOT / 'arch/x86_64/fuzz-lock.json').read_text())['packages']; cache = nexus_paths.cache('fuzz'); cache.mkdir(parents=True, exist_ok=True)
    out = folder / 'stress'; out.mkdir(exist_ok=True); puts = []
    for name in ('stress-ng', 'libapparmor1', 'libegl1', 'libgles2', 'libipsec-mb2', 'libjudydebian1', 'libkmod2', 'libmpfr6', 'libsctp1', 'libxxhash0'):
        entry = lock[name]; deb = cache / Path(entry['url']).name
        if not deb.exists(): deb.write_bytes(urllib.request.urlopen(urllib.request.Request(entry['url'], headers={'User-Agent': 'nexus-test-fetch'}), timeout=120).read())
        data = deb.read_bytes()
        if len(data) != entry['size'] or hashlib.sha256(data).hexdigest() != entry['sha256']: raise SystemExit('checksum mismatch: ' + str(deb))
        at = 8; members = {}
        while at < len(data):
            n = data[at:at + 16].decode().strip().rstrip('/'); size = int(data[at + 48:at + 58]); members[n] = data[at + 60:at + 60 + size]; at += 60 + size + (size & 1)
        tar = tarfile.open(fileobj=io.BytesIO(next(v for k, v in members.items() if k.startswith('data.tar'))))
        files = {m.name.lstrip('./'): m for m in tar.getmembers()}
        for path, m in files.items():
            if not (path == 'usr/bin/stress-ng' or path.startswith(('usr/lib/x86_64-linux-gnu/', 'lib/x86_64-linux-gnu/'))) or m.isdir(): continue
            target = m
            for _ in range(8):
                if not target.issym(): break
                link = str(Path(target.name.lstrip('./')).parent / target.linkname).replace('\\', '/'); target = files.get(link)
                if target is None: break
            if target is None or not target.isfile(): continue
            host = out / path.replace('/', '_'); host.write_bytes(tar.extractfile(target).read()); puts.append((host, path))
    return puts


def stage():
    overlay = WORK / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
    soak = ROOT / 'tests/soak'; files = WORK / 'stage'; files.mkdir(exist_ok=True)
    session = f'/nexus/soak/soak.sh\n{args.hours:g}\n{args.cycle}\n' if args.program == 'soak' else f'/nexus/soak/stressng.sh\n{args.hours:g}\n{args.stress_seconds}\n4\n'
    (files / 'desktop.args').write_bytes(f'--aurora\n/bin/bash\n{session}'.encode())
    (files / 'login.conf').write_bytes(b'autologin=1\nlock_after=0\nlock_on_sleep=0\n')
    puts = [(OUT / 'desktop.elf', 'sbin/init'), (OUT / 'aurora_app.elf', 'bin/aurora-app'), (files / 'desktop.args', 'nexus/desktop.args'),
            (files / 'login.conf', 'home/nexus/.aurora/login.conf')]
    for name in ('soak.sh', 'stressng.sh', 'video.html', 'canvas.html', 'storage.html'):   # LF: git checks them out with CRLF on Windows, bash stops at the first function
        (files / name).write_bytes((soak / name).read_bytes().replace(b'\r\n', b'\n')); puts.append((files / name, 'nexus/soak/' + name))
    (files / 'pstore.bin').write_bytes(bytes(128 * 1024)); puts.append((files / 'pstore.bin', 'nexus/crash/pstore.bin'))   # the crash log, opted in
    if args.program == 'stressng': puts += stress_files(files)
    x64_overlay.stage(BASE, overlay, puts)
    return overlay


def verdict(log, elapsed, stats, cut_short=False):
    lines = log.splitlines(); problems = []
    for i, line in enumerate(lines):
        if '[64] KERNEL_FAULT' in line or '!KR:' in line or 'kguard: killed' in line or '[64] FAIL:' in line or re.search(r'WATCHDOG: (BUG|INFO)|KDEBUG BUG|KMEMLEAK unreferenced', line):
            problems.append(line.strip()[:240])
    system_crashes, app_crashes = [], []
    for i, line in enumerate(lines):
        if '[64] USER_FAULT' not in line: continue
        image = next((l.split()[2] for l in lines[i + 1:i + 4] if '[64] FAULT_IMAGE ' in l), '?')
        (system_crashes if image in SYSTEM else app_crashes).append(image)
    steps_failed = [l.strip() for l in lines if l.startswith('SOAK STEP') and ' FAIL' in l]
    copy_failed = [l for l in steps_failed if 'STEP copy' in l]
    quiet = []
    for l in lines:
        m = re.match(r'SOAK MEM quiet t=(\d+)(.*)', l)
        if m: quiet.append((int(m.group(1)), {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', m.group(2))}))
    def kernel_kb(sample): return sample.get('Slab', 0) + sample.get('PageTables', 0) + sample.get('KernelStack', 0)
    after_hour = [q_ for q_ in quiet if q_[0] >= 3600]
    growth = per_cycle = None
    if len(after_hour) >= 2:
        first, last = kernel_kb(after_hour[0][1]), kernel_kb(after_hour[-1][1]); growth = last - first; per_cycle = round(growth / (len(after_hour) - 1), 1)
        if growth > max(16384, first // 10): problems.append(f'kernel memory grew {growth} KiB ({first} -> {last} KiB Slab+PageTables+KernelStack)')
    if system_crashes: problems.append('system process crashed: ' + ', '.join(system_crashes))
    if copy_failed: problems.append('copy verification failed: ' + '; '.join(copy_failed))
    if stats['max_gap_s'] > 300: problems.append(f'heartbeat gap {stats["max_gap_s"]} s')
    if stats['sleeps'] != stats['woke']: problems.append(f'{stats["sleeps"] - stats["woke"]} sleeps did not wake')
    if stats['sleep_failed']: problems.append(f'{stats["sleep_failed"]} sleep requests never suspended the machine')   # stab3 r2
    cycles = max([int(x) for x in re.findall(r'SOAK CYCLE (\d+)', log)] + [0])
    if not cycles: problems.append('no soak cycle ran')   # stab3 r2: a session program that ends at once is not a pass
    if not cut_short and elapsed < args.hours * 3600 * 0.95 and 'SOAK DONE' not in log: problems.append(f'stopped early after {elapsed / 3600:.2f} h')
    result = {'hours': round(elapsed / 3600, 2), 'cycles': cycles, 'smp': args.smp, 'kernel': args.kernel, **stats,
              'kernel_memory_kb_first_last_growth': [kernel_kb(after_hour[0][1]) if after_hour else None, kernel_kb(after_hour[-1][1]) if after_hour else None, growth],
              'kernel_memory_kb_per_cycle': per_cycle,
              'quiet_samples': quiet, 'app_crashes': app_crashes, 'steps_failed': steps_failed, 'problems': problems}
    (WORK / 'soak.json').write_text(json.dumps(result, indent=1))
    print(json.dumps({k: v for k, v in result.items() if k not in ('quiet_samples', 'events')}, indent=1))
    print(('PASS' if not problems else 'FAIL') + f' soak {elapsed / 3600:.2f} h, {cycles} cycles, {stats["sleeps"]} sleeps, {stats["net_cycles"]} network cycles'
          + ('' if per_cycle is None else f', kernel memory {per_cycle:+g} KiB per cycle') + (' (the run was cut short)' if cut_short else ''))
    return 0 if not problems else 1


def judge():
    """A run that did not end by itself, or one still running: the serial log so far, the host's events up to the last one."""
    log = (WORK / 'serial.log').read_bytes().decode('latin1'); beats = [int(t) for t in re.findall(r'SOAK ALIVE t=(\d+)', log)]
    if not beats: raise SystemExit('no heartbeat in ' + str(WORK / 'serial.log'))
    stats = {'sleeps': 0, 'woke': 0, 'sleep_failed': 0, 'net_cycles': 0, 'max_gap_s': 0, 'events': []}
    if (WORK / 'progress.json').exists(): stats.update(json.loads((WORK / 'progress.json').read_text()))
    stats['max_gap_s'] = max([stats['max_gap_s']] + [b - a for a, b in zip(beats, beats[1:])])   # by the guest's clock
    return verdict(log, beats[-1], stats, cut_short='SOAK DONE' not in log)


def main():
    if args.judge: return judge()
    overlay = stage(); serial = WORK / 'serial.log'; serial.unlink(missing_ok=True); (WORK / 'progress.json').unlink(missing_ok=True)
    if args.stage_only: print('staged', overlay, overlay.stat().st_size); return 0
    accel = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', CPU] if args.accel == 'whpx' else ['-accel', 'tcg', '-cpu', 'max']
    command = [QEMU, *accel, '-smp', str(args.smp), '-m', args.memory, '-machine', 'q35', '-global', 'ICH9-LPC.disable_s3=0',
               '-drive', f'file={IMAGE},format=raw,if=floppy,readonly=on', '-boot', 'a',
               '-drive', f'if=none,id=root,file={overlay},format=qcow2', '-device', 'nvme,serial=nexus-root,drive=root',
               '-vga', 'none', '-device', 'virtio-vga', '-display', 'none', '-netdev', 'user,id=network', '-device', 'e1000e,netdev=network',
               # stab3 r2: no usb-kbd - QMP key events go to the newest keyboard and QEMU's USB HID keyboard has no Sleep key
               # (only the keyboard usage page), so every "sleep" qcode was dropped and the 11-15 soak never suspended; the
               # PS/2 keyboard (i8042) sends E0 5F, which Aurora takes as KEY_SLEEP (as in test_x64_aurora_power)
               '-audiodev', 'none,id=snd0', '-device', 'AC97,audiodev=snd0', '-device', 'qemu-xhci', '-device', 'usb-tablet',
               '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', '-serial', f'file:{serial}',
               '-qmp', f'tcp:127.0.0.1:{args.qmp_port},server=on,wait=off', '-no-reboot']
    (WORK / 'cmd.json').write_text(json.dumps(command, indent=1))
    proc = subprocess.Popen(command, stdout=(WORK / 'qemu.log').open('wb'), stderr=subprocess.STDOUT)
    if args.marker:   # removed when this script ends, however it ends
        import atexit
        stamp = lambda t: time.strftime('%Y-%m-%d %H:%M', time.localtime(t))
        args.marker.write_text(f'stab3 soak ({args.program}, {args.smp} vCPU, {args.memory} MiB) running since {stamp(time.time())}, '
                               f'expected end {stamp(time.time() + args.hours * 3600 + 600)}, QEMU PID {proc.pid}\n')
        atexit.register(lambda: args.marker.unlink(missing_ok=True))
    nexus_paths.unthrottle(proc.pid); q = Qmp(args.qmp_port)
    start = time.time(); deadline = start + args.hours * 3600 + 1800
    stats = {'sleeps': 0, 'woke': 0, 'sleep_failed': 0, 'net_cycles': 0, 'max_gap_s': 0, 'events': []}
    next_sleep = start + args.suspend_every * 60 if args.suspend_every else None
    next_net = start + args.net_every * 60 if args.net_every else None
    last_beat = time.time(); asleep_since = None
    def text(): return serial.read_bytes().decode('latin1') if serial.exists() else ''
    def note(event):
        stats['events'].append([round(time.time() - start), event]); print(f'[{(time.time() - start) / 60:7.1f} min] {event}', flush=True)
        (WORK / 'progress.json').write_text(json.dumps(stats))   # for --judge
    seen_beats = 0
    while time.time() < deadline and proc.poll() is None:
        time.sleep(15)
        log = text(); beats = log.count('SOAK ALIVE')
        if beats != seen_beats: seen_beats = beats; last_beat = time.time()
        gap = time.time() - last_beat
        if asleep_since is None: stats['max_gap_s'] = max(stats['max_gap_s'], round(gap))
        if 'SOAK DONE' in log: note('soak script finished'); break
        if (WORK / 'overlay.qcow2').stat().st_size > (3 << 30):   # disk budget of the run folder (4 GB cap)
            note('overlay.qcow2 passed 3 GiB: stopping the soak (disk budget)'); stats['stopped_for_disk'] = True; break
        if gap > 600 and asleep_since is None: note(f'HANG: no heartbeat for {gap:.0f} s'); break
        if not beats and gap > 300: note('no heartbeat at all: the session program did not start (serial.log)'); break
        now = time.time()
        if next_sleep and now >= next_sleep and 'AURORA READY' in log:
            next_sleep = now + args.suspend_every * 60; before = len(log)
            q.cmd('input-send-event', {'events': [{'type': 'key', 'data': {'down': True, 'key': {'type': 'qcode', 'data': 'sleep'}}}]})
            q.cmd('input-send-event', {'events': [{'type': 'key', 'data': {'down': False, 'key': {'type': 'qcode', 'data': 'sleep'}}}]})
            for _ in range(60):
                time.sleep(2)
                if q.cmd('query-status').get('return', {}).get('status') == 'suspended': break
            if q.cmd('query-status').get('return', {}).get('status') == 'suspended':
                stats['sleeps'] += 1; asleep_since = time.time(); time.sleep(10); q.cmd('system_wakeup')
                for _ in range(45):
                    time.sleep(2)
                    if 'PM: woke from S3' in text()[before:]: stats['woke'] += 1; break
                note(f'sleep {stats["sleeps"]}: woke={"PM: woke from S3" in text()[before:]}')
                asleep_since = None; last_beat = time.time()
            else: stats['sleep_failed'] += 1; note('sleep key: the machine did not suspend within 120 s')   # stab3 r2: a problem
        if next_net and now >= next_net:
            next_net = now + args.net_every * 60
            q.cmd('set_link', {'name': 'network', 'up': False}); time.sleep(60); q.cmd('set_link', {'name': 'network', 'up': True})
            stats['net_cycles'] += 1; note(f'network down/up {stats["net_cycles"]}')
    try: q.cmd('quit')
    except Exception: pass
    try: proc.wait(timeout=60)
    except subprocess.TimeoutExpired: proc.kill()
    code = verdict(text(), time.time() - start, stats)
    if not code: (WORK / 'overlay.qcow2').unlink(missing_ok=True)
    return code


sys.exit(main())
