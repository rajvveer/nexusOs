"""Windows games on NexusOS, the io side: sound, timing (and, in test_wine_io_input.py / test_wine_io_pad.py, mouse,
keyboard and controllers) of Windows programs under Wine, checked on real output.

    python -I tests/test_wine_io.py WORK --disk PREPARED.img [--suite sound,time] [--bits 64,32] [--smp 4] [--memory 2048]
           [--audio ac97|hda] [--accel auto|whpx|tcg] [--qmp-port 4960] [--http-port 9360] [--keep] [--winedebug CHANNELS]

PREPARED.img: a desktop disk with Wine (wine_install.py) and the io parts (gameio_install.py); it is only read (the test's
files and the guest's writes go into a qcow2 overlay in WORK). The worktree's Aurora, aurora-app and runner are staged.
Programs: tests/wine/wisound.c, witime.c built here with zig for x86_64 and x86 (GDI/console only, no 3D).

  sound   every API a game uses plays a sine of its own frequency (waveOut, DirectSound static / streaming / looping /
          several buffers at once / 3D, XAudio2 2.9 + 2.8 + 2.7, WASAPI shared event-driven and polling, exclusive), then
          four processes at once (64- and 32-bit), then two players next to busy threads on every CPU. QEMU's wav backend
          captures the output; every tone must be found with its length, level and without a gap (20 ms windows fitted
          with all expected sines; residual = clicks), the 3D source on the left then on the right.
  time    witime.exe: QueryPerformanceCounter, Sleep(1) with timeBeginPeriod(1), waitable timers (also high-resolution),
          the 1 ms multimedia timer, event wake-up latency, 60 fps frame pacing (idle and with every CPU busy).
Result: WORK/result.json (each check with its evidence, the tone table, the timing numbers), WORK/serial.log.
"""
from pathlib import Path
import argparse
import json
import re
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import aurora_vm  # noqa: E402
import wine_host  # noqa: E402
import wine_io_vm as io  # noqa: E402

ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path)
ap.add_argument('--disk', type=Path, required=True, help='prepared desktop disk (read only)')
ap.add_argument('--suite', default='sound,time'); ap.add_argument('--bits', default='64,32')
ap.add_argument('--smp', type=int, default=4); ap.add_argument('--memory', type=int, default=2048)
ap.add_argument('--audio', default='ac97', choices=('ac97', 'hda'))
ap.add_argument('--accel', default='auto', choices=('auto', 'whpx', 'tcg', 'whpx-apic'), help='whpx-apic: WHPX with the local APIC of the hypervisor (kernel-irqchip=on), an experiment')
ap.add_argument('--qmp-port', type=int, default=4960); ap.add_argument('--http-port', type=int, default=9360); ap.add_argument('--tcp-port', type=int, default=9361)
ap.add_argument('--keep', action='store_true', help='keep the wav capture'); ap.add_argument('--winedebug', default='err+all,fixme-all')
ap.add_argument('--seconds', type=float, default=3.0, help='length of each tone')
ap.add_argument('--wav-options', default='', help='extra options of the wav audiodev, e.g. timer-period=5000,out.buffer-length=40000 (the launcher\'s dsound settings)')
ap.add_argument('--baseline', action='store_true', help='record what happens, exit 0 even with failed checks')
ap.add_argument('--commit-prefix', action='store_true', help='with --suite prefix: write the overlay (the new Wine prefix and the staged build) into --disk afterwards (a scratch copy only)')
args = ap.parse_args()
args.winedebug = args.winedebug.replace('/', ',')   # cmd.exe splits batch arguments at commas: err+all/fixme-all works too
args.wav_options = args.wav_options.replace(':', '=').replace('/', ',')   # and at '=': timer-period:5000/out.buffer-length:40000
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
SUITES = set(args.suite.replace('+', ',').split(',')); BITS = [int(b) for b in args.bits.replace('+', ',').split(',')]   # '+' works as the list separator too: cmd.exe splits batch arguments at commas
EXE = '/home/nexus/wi/'
started = time.time(); checks = []
result = {'test': 'wine_io', 'passed': False, 'suites': sorted(SUITES), 'bits': BITS, 'smp': args.smp, 'audio': args.audio, 'checks': checks}


def check(suite, name, ok, detail=''):
    checks.append({'suite': suite, 'check': name, 'ok': bool(ok), 'detail': str(detail)[:900]})
    print('%s %-6s %s%s' % ('PASS' if ok else 'FAIL', suite, name, '' if ok else '  (%s)' % str(detail)[:400]), flush=True)
    return bool(ok)


# ---------------------------------------------------------------- the plan: (tag, argv, tones)
# tones: [(hz, seconds, amplitude, kind)], kind: None | 'left-right'
S = args.seconds
def sound_plan(bits):
    base = 0 if bits == 64 else 2600
    def f(hz): return hz + base
    exe = io.WINE, EXE + 'wisound%d.exe' % bits
    plan = [('waveout', [*exe, 'waveout', f(400), S], [(f(400), S, 0.2, None)]),
            ('dsstatic', [*exe, 'dsstatic', f(500), S], [(f(500), S, 0.2, None)]),
            ('dsstream', [*exe, 'dsstream', f(600), S], [(f(600), S, 0.2, None)]),
            ('dsloop', [*exe, 'dsloop', f(700), S], [(f(700), S, 0.2, None)]),
            ('dsmulti', [*exe, 'dsmulti', 4, f(800), 150, S], [(f(800) + 150 * i, S, 0.1, None) for i in range(4)]),
            ('ds3d', [*exe, 'ds3d', f(1400), S], [(f(1400), S, None, 'left-right')]),
            ('xa29', [*exe, 'xa2', 'xaudio2_9.dll', f(1600), S], [(f(1600), S, 0.2, None)]),
            ('xa28', [*exe, 'xa2', 'xaudio2_8.dll', f(1700), S], [(f(1700), S, 0.2, None)]),
            ('xa27', [*exe, 'xa2', 'xaudio2_7', f(1800), S], [(f(1800), S, 0.2, None)]),
            ('wasapiev', [*exe, 'wasapi', 'event', f(2000), S], [(f(2000), S, 0.2, None)]),
            ('wasapipoll', [*exe, 'wasapi', 'poll', f(2200), S], [(f(2200), S, 0.2, None)]),
            ('wasapiexcl', [*exe, 'wasapi', 'excl', f(2400), S], [(f(2400), S, 0.2, None)])]
    if bits == 64: plan.append(('wasapiexclev', [*exe, 'wasapi', 'exclev', f(2500), S], []))   # Wine 10.0: AUDCLNT_E_DEVICE_IN_USE (mmdevapi FIXME), recorded only
    return [('%s%d' % (tag, bits), [str(a) for a in argv], tones) for tag, argv, tones in plan]


MULTI = [('mp1', 64, ['dsstream', 5300, 6], 5300), ('mp2', 32, ['wasapi', 'event', 5500, 6], 5500), ('mp3', 64, ['xa2', 'xaudio2_9.dll', 5700, 6], 5700),
         ('mp4', 32, ['waveout', 5900, 6], 5900)]
BUSY = [('busy1', 64, ['dsstream', 6100, 8], 6100), ('busy2', 64, ['wasapi', 'event', 6300, 8], 6300)]


LATENCY = [('dsound', 1000), ('xa2', 1500), ('wasapi', 2000)]


class Sampler(threading.Thread):
    """Wall-clock times at which the serial log and the wav capture reached each size (polled every 0.5 ms)."""
    def __init__(self, serial, wav):
        super().__init__(daemon=True); self.files = (Path(serial), Path(wav)); self.samples = ([], []); self.done = threading.Event()
    def run(self):
        last = [0, 0]
        while not self.done.is_set():
            now = time.perf_counter()
            for i, f in enumerate(self.files):
                try: size = f.stat().st_size
                except OSError: continue
                if size != last[i]: last[i] = size; self.samples[i].append((now, size))
            time.sleep(0.0005)
    def when(self, index, size):
        """The time the file `index` first had at least `size` bytes, or None."""
        for t, have in self.samples[index]:
            if have >= size: return t
        return None


def guest_script():
    s = io.Script(args.http_port, args.winedebug); s.prefix()
    if 'sound' in SUITES:
        s.mark('PHASE sound'); s.run('info', 300, io.WINE, EXE + 'wisound%d.exe' % BITS[0], 'info')
        for bits in BITS:
            for tag, argv, _ in sound_plan(bits): s.run(tag, 120, *argv); s.cmd('sleep', '700')
        s.mark('PHASE sound-multi')
        for tag, bits, argv, _ in MULTI:
            if bits in BITS: s.bg(tag, io.WINE, EXE + 'wisound%d.exe' % bits, *map(str, argv))
        for tag, bits, _, _ in MULTI:
            if bits in BITS: s.wait(tag, 120)
        s.cmd('sleep', '700'); s.mark('PHASE sound-busy')
        s.bg('burn', io.WINE, EXE + 'wisound%d.exe' % BITS[0], 'burn', str(args.smp), '11'); s.cmd('sleep', '1500')
        for tag, bits, argv, _ in BUSY: s.bg(tag, io.WINE, EXE + 'wisound%d.exe' % BITS[0], *map(str, argv))
        for tag, _, _, _ in BUSY: s.wait(tag, 120)
        s.wait('burn', 60); s.cmd('sleep', '700')
    if 'time' in SUITES:
        s.mark('PHASE time')
        for bits in BITS: s.run('time%d' % bits, 600, io.WINE, EXE + 'witime%d.exe' % bits)
    if 'latency' in SUITES:
        s.mark('PHASE latency')
        for api, hz in LATENCY: s.run('lat_' + api, 300, io.WINE, EXE + 'wisound%d.exe' % BITS[0], 'burst', api, str(hz), '14'); s.cmd('sleep', '700')
    if 'ktime' in SUITES:
        s.mark('PHASE ktime'); s.run('ktime', 600, EXE + 'gameio-timer', '200'); s.cmd('cat', '/proc/timer_list'); s.cmd('cat', '/proc/interrupts')
    s.finish(); return s.text()


def program_checks(c, suite, tag, required=True):
    """The program's own WI verdicts for one runner job."""
    status, ms = c.end(tag); text = c.output(tag); lines = io.wi_lines(text); failed = [l for l in lines if l[0] == 'FAIL']
    summary = re.search(r'WI SUMMARY \S+ bits=\d+ pass=(\d+) fail=(\d+)', text)
    result.setdefault('programs', {})[tag] = {'status': status, 'ms': ms, 'pass': summary and int(summary.group(1)), 'fail': summary and int(summary.group(2)),
                                             'failed': ['%s: %s' % (t, d) for _, t, d in failed], 'info': ['%s: %s' % (t, d) for k, t, d in lines if k == 'INFO']}
    ok = status == '0' and summary and summary.group(2) == '0' and int(summary.group(1)) > 0
    if required: check(suite, '%s: the program\'s own checks pass (%s)' % (tag, summary.group(0) if summary else 'no summary, status %s' % status), ok,
                       '; '.join('%s: %s' % (t, d) for _, t, d in failed)[:800] or text[-400:])
    return ok


vm = servers = None
try:
    programs = io.build_programs(WORK / 'bin', ['wisound', 'witime'], BITS)
    script = guest_script(); (WORK / 'wine-test.script').write_text(script)
    files = io.tree_files(script)
    for name, path in programs.items(): files['home/nexus/wi/' + name] = path
    if 'ktime' in SUITES: files['home/nexus/wi/gameio-timer'] = io.build_linux(WORK / 'bin', 'gameio_timer_user.c', 'gameio-timer')
    servers = wine_host.HostServers(args.http_port, args.tcp_port)
    wav = WORK / 'audio.wav'
    vm = io.IoVm(WORK, args.disk, files, args.qmp_port, args.accel, smp=args.smp, memory=args.memory, audio=args.audio, wav=wav, wav_options=args.wav_options)
    sampler = Sampler(vm.serial, wav) if 'latency' in SUITES else None
    if sampler: sampler.start()
    result['accel'] = vm.accel; c = io.Conductor(vm, servers)
    vm.wait(r'AURORA READY', seconds=300)
    deadline = time.time() + 3600
    while time.time() < deadline:
        log = vm.text()
        if re.search(r'\[64\] WR DONE failures=\d+', log) or vm.proc.poll() is not None: break
        time.sleep(1)
    log = vm.text(); done = re.search(r'\[64\] WR DONE failures=(\d+)', log)
    check('run', 'guest script finished', done, log[-400:])
    time.sleep(1.5)                          # let QEMU write the tail of the capture
    if args.commit_prefix and SUITES == {'prefix'} and done and done.group(1) == '0':
        import subprocess
        io.nexus_paths_module().refuse_user_disk(args.disk, '--commit-prefix')
        vm.close(keep_overlay=True)
        subprocess.run([aurora_vm.QEMU_IMG, 'commit', '-q', str(vm.overlay)], check=True); vm.overlay.unlink(missing_ok=True)
        print('COMMITTED the prefix overlay into', args.disk, flush=True)
    vm.close(); vm_closed = True
    status, ms = c.end('boot'); result['wineboot_seconds'] = round((ms or 0) / 1000, 1)
    check('run', 'wineboot --init (%.0f s)' % ((ms or 0) / 1000), status == '0', status)
    if 'sound' in SUITES:
        result['sound_info'] = [d for k, t, d in io.wi_lines(c.output('info')) if k == 'INFO']
        every = [(tag, tones) for bits in BITS for tag, _, tones in sound_plan(bits)]
        every += [(tag, [(hz, argv[-1], 0.2, None)]) for tag, bits, argv, hz in MULTI if bits in BITS] + [(tag, [(hz, argv[-1], 0.2, None)]) for tag, _, argv, hz in BUSY]
        for tag, _ in every: program_checks(c, 'sound', tag, required=not tag.startswith('wasapiexclev'))
        if check('sound', 'QEMU captured audio (%s)' % wav.name, wav.is_file() and wav.stat().st_size > 100000, wav.stat().st_size if wav.is_file() else 'missing'):
            samples, rate = io.load_wav(wav); result['capture_seconds'] = round(len(samples) / rate, 2)
            frequencies = sorted({hz for _, tones in every for hz, *_ in tones})
            times, tracks, residual = io.tone_tracks(samples, rate, frequencies)
            table = result['tones'] = {}
            for tag, tones in every:
                for hz, seconds, amplitude, kind in tones:
                    r = io.tone_summary(times, tracks[hz], residual, amplitude or 0.2, threshold=0.35 if kind else 0.5); table['%s@%d' % (tag, hz)] = r
                    name = '%s: the %d Hz tone' % (tag, hz)
                    if not check('sound', name + ' is in the captured audio', r['present_s'] > 0.2, r): continue
                    check('sound', name + ' plays for its %.1f s without a gap (longest run %.2f s, gaps %d)' % (seconds, r['longest_s'], r['gaps']),
                          r['gaps'] == 0 and seconds - 0.2 <= r['longest_s'] <= seconds + 0.45, r)
                    if amplitude: check('sound', name + ' has its level (%.3f, measured %s)' % (amplitude, r['amplitude']),
                                        r['amplitude'] and amplitude * 0.8 <= r['amplitude'][0] and r['amplitude'][1] <= amplitude * 1.2, r)
                    if kind == 'left-right':
                        import numpy as np
                        present = tracks[hz].max(axis=1) >= 0.05; index = np.flatnonzero(present)
                        if len(index) > 40:
                            quarter = len(index) // 4; first = tracks[hz][index[quarter // 2:quarter * 2 - quarter // 2]].mean(axis=0); second = tracks[hz][index[quarter * 2 + quarter // 2:len(index) - quarter // 2]].mean(axis=0)
                            r['first_half_lr'] = [round(float(v), 4) for v in first]; r['second_half_lr'] = [round(float(v), 4) for v in second]
                            check('sound', '%s: the 3D source is left of the listener, then right (L/R %.3f/%.3f then %.3f/%.3f)' % (tag, first[0], first[-1], second[0], second[-1]),
                                  first[0] > first[-1] * 1.5 and second[-1] > second[0] * 1.5, r)
                        else: check('sound', '%s: the 3D source is left of the listener, then right' % tag, False, 'tone too short')
            # clicks: residual of the fit while only the expected tones play (measured, judged by comparison in the report)
            loud = residual.max(axis=1); result['residual'] = {'p50': round(float(sorted(loud)[len(loud) // 2]), 5), 'max': round(float(loud.max()), 5)}
    if 'time' in SUITES:
        for bits in BITS:
            program_checks(c, 'time', 'time%d' % bits)
    if 'latency' in SUITES and sampler:
        sampler.done.set(); sampler.join(5); raw = vm.serial.read_bytes(); table = result['latency'] = {}
        samples, rate = io.load_wav(wav); import numpy as np
        steps = [b - a for (_, a), (_, b) in zip(sampler.samples[1], sampler.samples[1][1:])]
        result['wav_write_step_bytes'] = sorted(set(steps))[:6]
        for api, hz in LATENCY:
            program_checks(c, 'latency', 'lat_' + api)
            marks = [sampler.when(0, m.end()) for m in re.finditer(rb'WI MARK burst api=%s n=\d+[^\r\n]*\r?\n' % api.encode(), raw)]
            times, tracks, _ = io.tone_tracks(samples, rate, [hz], window_s=0.004, step_s=0.001)
            loud = tracks[hz].max(axis=1) >= 0.2; edges = np.flatnonzero(loud[1:] & ~loud[:-1]) + 1; onsets = []
            for e in edges:
                if not onsets or times[e] - onsets[-1] > 0.3: onsets.append(float(times[e]))
            arrived = [sampler.when(1, 44 + int(t * rate) * 4) for t in onsets]
            pairs = [(a - m) * 1000 for m, a in zip(marks, arrived) if m is not None and a is not None] if len(marks) == len(onsets) else []
            entry = table[api] = {'bursts_marked': len(marks), 'bursts_heard': len(onsets), 'latency_ms': [round(v, 1) for v in pairs]}
            if pairs: entry.update(min_ms=round(min(pairs), 1), median_ms=round(sorted(pairs)[len(pairs) // 2], 1), max_ms=round(max(pairs), 1))
            check('latency', '%s: every burst is heard once (%d marked, %d in the capture)' % (api, len(marks), len(onsets)), len(marks) >= 10 and len(marks) == len(onsets), entry)
            if pairs: check('latency', '%s: from the API call to QEMU\'s audio output: median %.0f ms (min %.0f, max %.0f; limit 120 ms)' % (api, entry['median_ms'], entry['min_ms'], entry['max_ms']),
                            entry['median_ms'] <= 120, entry)
    if 'ktime' in SUITES:
        lines = re.findall(r'WR ktime\| (KT [^\r\n]*)', log); result['ktime'] = lines
        waits = [re.match(r'KT (\S+) ([\d.]+) n=(\d+) early=(\d+) min=([\d.]+) mean=([\d.]+) p50=([\d.]+) p99=([\d.]+) max=([\d.]+)', l) for l in lines]
        waits = [m for m in waits if m]
        check('ktime', 'gameio-timer ran every primitive (%d rows)' % len(waits), len(waits) == 48 and 'KT DONE' in lines[-1:], lines[-3:])
        early = [(m.group(1), m.group(2), int(m.group(4))) for m in waits if int(m.group(4))]
        check('ktime', 'no timed wait returns before its time (select, poll, nanosleep, clock_nanosleep, epoll_wait, ppoll, futex, timerfd)', not early, early)
        late = [(m.group(1), m.group(2), float(m.group(6)), float(m.group(8))) for m in waits if float(m.group(6)) > float(m.group(2)) + (2.0 if m.group(1) in ('poll', 'epoll_wait') else 1.2) or
                float(m.group(8)) > float(m.group(2)) + (3.6 if m.group(1) in ('poll', 'epoll_wait') else 2.8)]
        check('ktime', 'timed waits are late by no more than this launcher delivers timer interrupts: mean within 1.2 ms, p99 within 2.8 ms of the requested time (poll/epoll_wait: whole milliseconds, +0.8)', not late, late)
    kernel = [line for line in log.splitlines() if 'KERNEL_FAULT' in line]
    check('run', 'no kernel fault', not kernel, kernel[:5])
    result['user_faults'] = len(re.findall(r'USER_FAULT', log)); result['alsa_errors'] = re.findall(r'ALSA lib[^\r\n]*', log)[:10]
    result['wine_errors'] = sorted(set(re.findall(r'\| [0-9a-f]{4}:err:[^\r\n]*', log)))[:40]
    result['passed'] = all(item['ok'] for item in checks)
finally:
    if vm: vm.close()
    if servers: servers.close()
    result['seconds'] = round(time.time() - started, 1)
    result['failed'] = [item for item in checks if not item['ok']]
    (WORK / 'result.json').write_text(json.dumps(result, indent=1) + '\n')
    if not args.keep: (WORK / 'audio.wav').unlink(missing_ok=True)
print('PASS Windows games io (%d checks)' % len(checks) if result['passed'] else 'FAIL Windows games io: %d of %d checks failed' % (len(result['failed']), len(checks)))
sys.exit(0 if result['passed'] or args.baseline else 1)
