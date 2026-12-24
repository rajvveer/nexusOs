"""Big-kernel-lock scalability and correctness (lock3b): arch/x86_64/lockbench_user.c booted as /sbin/init.

    python -I tests/test_x64_lockbench.py WORK [--tree TREE] [--smp 1,2,4] [--accel whpx|tcg] [--phases micro,race,unlocked,hackbench,build]
        [--perfprof] [--debug] [--repeat N] [--qmp-port 4900] [--label NAME] [--quick] [--strict-scale X]

Each -smp value boots the q35 machine (NVMe root holding apps64.img + the bench, virtio-vga, 2 GiB) once per repeat and
records the bench's lines: per-call throughput by thread count (micro), the contention correctness checks (race),
the BKL-free paths' semantics under contention (unlocked), hackbench over pipes and AF_UNIX sockets, and a "make -j4" of 48 fork+exec jobs (wall times). With --perfprof the kernel
runs with perf.prof and the host reads the big-lock counters (QMP pmemsave, perf_vm.PerfVm.perfprof) at the begin/end
marker of every phase: BKL wait/hold per second and the top holders per phase. --debug boots TREE's debug kernel
(out/nexus64-debug.img: lockdep, KDEBUG, memdebug, watchdog) and fails on any KDEBUG/KMEMLEAK/WATCHDOG report.
--tree selects the kernel image (an A/B base build); the bench program always comes from this tree.
Pass/fail: every boot reaches "LOCKBENCH DONE", exits 33 (init exit 0), no FAIL/fault/report line. --strict-scale X also
requires the 4-CPU micro scale of each BKL-free call (getrandom ... mprotect) to reach X (no default: hosts differ).
Results: WORK/result.json; prints one summary line per boot and "LOCKBENCH TESTS PASSED|FAILED".
"""
from pathlib import Path
import argparse
import importlib.util
import json
import re
import shutil
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import nexus_paths  # noqa: E402
import perf_vm  # noqa: E402
import hostload  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
QEMU = Path(r'C:\Program Files\qemu\qemu-system-x86_64.exe')
parser = argparse.ArgumentParser()
parser.add_argument('work', nargs='?', default=str(nexus_paths.runs('native64-lockbench')))
parser.add_argument('--tree', type=Path, default=ROOT)
parser.add_argument('--smp', default='1,2,4')
parser.add_argument('--accel', default='auto')
parser.add_argument('--phases', default='micro,race,unlocked,hackbench,build')
parser.add_argument('--perfprof', action='store_true')
parser.add_argument('--debug', action='store_true')
parser.add_argument('--repeat', type=int, default=1)
parser.add_argument('--qmp-port', type=int, default=4900)
parser.add_argument('--label', default='')
parser.add_argument('--quick', action='store_true', help='0.25 s per micro case')
parser.add_argument('--memory', default='2048')
parser.add_argument('--timeout', type=int, default=900)
parser.add_argument('--strict-scale', type=float, default=None)
parser.add_argument('--cmdline', default='')
options = parser.parse_args()
WORK = Path(options.work).resolve(); WORK.mkdir(parents=True, exist_ok=True)
OUT = options.tree / 'arch/x86_64/out'
spec = importlib.util.spec_from_file_location('lockbench_fatput', ROOT / 'userland/fatput.py'); fatput = importlib.util.module_from_spec(spec); spec.loader.exec_module(fatput)
accel = options.accel if options.accel != 'auto' else ('whpx' if perf_vm.build.whpx_available() else 'tcg')

app = WORK / 'lockbench_user.elf'
subprocess.run([str(ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'), 'cc', '-target', 'x86_64-linux-gnu.2.36', '-O2', '-fPIE', '-pie', '-pthread',
                '-Wall', '-Wextra', '-Werror', str(ROOT / 'arch/x86_64/lockbench_user.c'), '-o', str(app)], check=True)
base = WORK / 'base.img'
base.unlink(missing_ok=True)
shutil.copyfile(OUT / 'apps64.img', base)
cfg = WORK / 'lockbench.cfg'; cfg.write_text(options.phases.replace(',', ' ') + (' quick' if options.quick else '') + '\n')
fatput.main(['fatput', str(base), 'put', str(app), 'sbin/init', 'put', str(cfg), 'nexus/lockbench.cfg'])
subprocess.run([sys.executable, '-I', str(ROOT / 'storage.py'), '512', str(base)], check=True, capture_output=True)
BAD = re.compile(r'LOCKBENCH FAIL[^\n]*|KERNEL_FAULT[^\n]*|USER_FAULT[^\n]*|\[64\] KDEBUG (BUG|=====|held locks)[^\n]*|\[64\] KMEMLEAK unreferenced[^\n]*|\[64\] WATCHDOG: [^\n]*|INFO: task [^\n]*|uncontained[^\n]*|'
                 r'!KR:[^\n]*|PANIC[^\n]*|panic:[^\n]*|ENOSYS syscall=[^\n]*')
BKL_FREE = ('getrandom', 'clock_gettime', 'gettimeofday', 'time', 'getpid_gettid_getuid', 'sched_yield', 'sched_getaffinity', 'getcpu',
            'nanosleep0', 'eventfd_rw', 'pipe_rw', 'epoll_wait', 'poll', 'ppoll', 'mmap_munmap', 'mprotect')


class Probe(perf_vm.PerfVm):
    """perf_vm.PerfVm's perfprof()/perfprof_report() on this harness's QMP connection (no PerfVm boot)."""
    def __init__(self, q, work, tree): self.q = q; self.work = work; self.tree = tree   # noqa: super not called on purpose


def boot(smp, attempt):
    tag = f'smp{smp}-{attempt}'
    disk = WORK / f'{tag}.img'; serial = WORK / f'{tag}.log'
    shutil.copyfile(base, disk); serial.unlink(missing_ok=True)
    floppy = OUT / ('nexus64-debug.img' if options.debug else 'nexus64.img')
    cpu = (['-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+ssse3,+sse4.1,+sse4.2,+popcnt'] if accel == 'whpx'
           else ['-accel', 'tcg,thread=multi', '-cpu', 'max'])
    cmdline = ' '.join(x for x in (options.cmdline, 'perf.prof' if options.perfprof else '') if x)
    command = [str(QEMU), *cpu, '-machine', 'q35', '-m', options.memory, '-smp', str(smp),
               '-drive', f'file={floppy},format=raw,if=floppy,readonly=on', '-drive', f'if=none,id=n0,file={disk},format=raw',
               '-device', 'nvme,serial=lockbench,drive=n0', '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
               '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4',
               '-qmp', f'tcp:127.0.0.1:{options.qmp_port},server=on,wait=off', '-name', 'NexusOS lockbench']
    if cmdline: command += ['-fw_cfg', f'name=opt/nexus/cmdline,string={cmdline}']
    load = hostload.HostLoad().start(); started = time.perf_counter()
    proc = subprocess.Popen(command, stdout=(WORK / f'{tag}.qemu.log').open('wb'), stderr=subprocess.STDOUT)
    unthrottled = perf_vm.build.unthrottle(proc.pid)
    q = None; probe = None; snaps = {}; bkl = {}; offset = 0; text = ''; marks = {}
    try:
        if options.perfprof:
            q = perf_vm.Qmp(options.qmp_port); probe = Probe(q, WORK, options.tree)
        deadline = time.time() + options.timeout
        while time.time() < deadline:
            if serial.exists():
                with serial.open('rb') as f: f.seek(offset); data = f.read()
                offset += len(data); text += data.decode('latin1')
            for m in re.finditer(r'LOCKBENCH PHASE (\w+) (begin|end) t=([0-9.]+)', text):
                key = (m.group(1), m.group(2))
                if key in marks: continue
                marks[key] = (time.perf_counter(), float(m.group(3)))
                if probe:
                    snaps[key] = probe.perfprof()
                    if m.group(2) == 'end' and (m.group(1), 'begin') in snaps:
                        b = (m.group(1), 'begin'); seconds = marks[key][0] - marks[b][0]
                        report = probe.perfprof_report(snaps[b], snaps[key])
                        if report:
                            t = report['bkl_total_ms']
                            bkl[m.group(1)] = {'seconds': round(seconds, 3), 'wait_ms_per_s': round(t['wait'] / seconds, 2), 'hold_ms_per_s': round(t['hold'] / seconds, 2),
                                               'acquires_per_s': round(t['acquires'] / seconds, 1), 'top': report['bkl'][:15],
                                               'taskless_sites': report['bkl_taskless_sites'][:8], 'kernel_top': report['kernel_top'][:15]}
            if proc.poll() is not None: break
            time.sleep(.02)
        if proc.poll() is None: proc.kill(); proc.wait(); code = 'timeout'
        else: code = proc.returncode
        if serial.exists():
            with serial.open('rb') as f: f.seek(offset); text += f.read().decode('latin1')
    finally:
        if q: q.close()
        if proc.poll() is None: proc.kill(); proc.wait()
        host = load.summary(started, exclude=str(WORK)); load.stop()
        disk.unlink(missing_ok=True)
    result = {'tag': tag, 'smp': smp, 'accel': accel, 'exit': code, 'host_load': host, 'unthrottled': unthrottled, 'debug': options.debug,
              'micro': {}, 'bkl': bkl}
    for m in re.finditer(r'LOCKBENCH micro op=(\S+) threads=(\d+) ops_s=(\d+) scale=([0-9.]+)', text):
        result['micro'].setdefault(m.group(1), {})[int(m.group(2))] = {'ops_s': int(m.group(3)), 'scale': float(m.group(4))}
    m = re.search(r'LOCKBENCH hackbench pipe_s=([0-9.]+) socket_s=([0-9.]+)', text)
    if m: result['hackbench'] = {'pipe_s': float(m.group(1)), 'socket_s': float(m.group(2))}
    m = re.search(r'LOCKBENCH build jobs=(\d+) parallel=(\d+) wall_s=([0-9.]+)', text)
    if m: result['build'] = {'jobs': int(m.group(1)), 'parallel': int(m.group(2)), 'wall_s': float(m.group(3))}
    m = re.search(r'LOCKBENCH race ok ([^\n]*)', text)
    if m: result['race'] = m.group(1).strip()
    m = re.search(r'LOCKBENCH unlocked ok ([^\n]*)', text)
    if m: result['unlocked'] = m.group(1).strip()
    bad = sorted({b.group(0)[:200] for b in BAD.finditer(text)})
    if options.debug:   # the validator's own totals: a boot where it was off, or that hides a report, does not pass
        stats = re.findall(r'\[64\] KDEBUG lockdep: (classes=\d+ edges=\d+ cycles=\d+[^\r\n]*)', text)
        result['lockdep'] = stats[-1] if stats else None
        if '[64] KDEBUG lockdep on' not in text or not stats: bad.append('lockdep was not active')
        elif not re.search(r'cycles=0 sleep_in_atomic=0 irq_inconsistent=0 io_owner=0', stats[-1]): bad.append('lockdep: ' + stats[-1])
    done = 'LOCKBENCH DONE' in text
    result['ok'] = code == 33 and done and not bad
    if options.strict_scale and smp >= 4:
        low = {op: v[smp]['scale'] for op, v in result['micro'].items() if op in BKL_FREE and smp in v and v[smp]['scale'] < options.strict_scale}
        if low: result['ok'] = False; result['low_scale'] = low
    result['bad'] = bad
    if not result['ok']: print(text[-6000:])
    return result


results = {'label': options.label, 'tree': str(options.tree), 'accel': accel, 'phases': options.phases, 'started': time.strftime('%Y-%m-%d %H:%M:%S'), 'boots': []}
failures = 0
for attempt in range(options.repeat):
    for smp in [int(v) for v in options.smp.split(',')]:
        if hostload.quiet_window(): print('QUIET_HOST window: not starting a VM; waiting', flush=True)
        while hostload.quiet_window(): time.sleep(60)
        r = boot(smp, attempt); results['boots'].append(r)
        if not r['ok']: failures += 1
        summary = {k: r.get(k) for k in ('tag', 'exit', 'ok', 'hackbench', 'build', 'race', 'unlocked', 'lockdep', 'bad')}
        summary['host'] = r['host_load']
        if r['bkl']: summary['bkl_wait_ms_per_s'] = {p: v['wait_ms_per_s'] for p, v in r['bkl'].items()}
        print('BOOT', json.dumps(summary), flush=True)
        for op, by in r['micro'].items():
            print('   ', op, ' '.join(f'T{t}={v["ops_s"]}/s(x{v["scale"]})' for t, v in sorted(by.items())), flush=True)
        (WORK / 'result.json').write_text(json.dumps(results, indent=1, default=str))
base.unlink(missing_ok=True)
print('LOCKBENCH TESTS', 'PASSED' if not failures else f'FAILED ({failures})', flush=True)
sys.exit(1 if failures else 0)
