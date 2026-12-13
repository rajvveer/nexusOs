"""NexusOS: what a hand-over between two processes costs, and how long a Windows program takes to start.
    python -I tests/bench_ipc.py WORK --disk PREPARED.img [--smp 4] [--memory 2048] [--rounds 4000] [--wine] [--wine-runs 6]
           [--accel auto|whpx|tcg] [--qmp-port 4964] [--http-port 9364] [--tcp-port 9365] [--label TEXT]
Boots the tree's kernel and desktop with the disk through an overlay and runs arch/x86_64/ipcbench_user.c (built
here): pipes, a socket pair and a futex pair, each back to back / with 100 us of work between the calls / with 2 ms
asleep between the calls. --wine also starts `wine cmd /c exit` several times (each start is some thousand Wine server
calls). A measurement, not a pass/fail test: it prints the numbers and writes WORK/result.json. The scheduler's idle
poll (process.c) is what moves them: without it every hand-over to a halted CPU is an interrupt and a wake-up from
HLT, in a virtual machine several exits to the hypervisor."""
from pathlib import Path
import argparse
import json
import re
import sys
import time
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import wine_host  # noqa: E402
import wine_io_vm as io  # noqa: E402

ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path); ap.add_argument('--disk', type=Path, required=True)
ap.add_argument('--smp', type=int, default=4); ap.add_argument('--memory', type=int, default=2048)
ap.add_argument('--rounds', type=int, default=4000); ap.add_argument('--wine', action='store_true'); ap.add_argument('--wine-runs', type=int, default=6)
ap.add_argument('--accel', default='auto', choices=('auto', 'whpx', 'tcg', 'whpx-apic'))
ap.add_argument('--qmp-port', type=int, default=4964); ap.add_argument('--http-port', type=int, default=9364); ap.add_argument('--tcp-port', type=int, default=9365)
ap.add_argument('--label', default=''); ap.add_argument('--storm', type=int, default=400, help='attach cycles of the ptrace storm (with --ptrace)'); ap.add_argument('--suspend', type=int, default=0, help='SECONDS: run tests/wine/wisuspend.c (64- and 32-bit) that long under Wine'); ap.add_argument('--signals', action='store_true', help='also run arch/x86_64/sigunblock_user.c'); ap.add_argument('--ptrace', action='store_true', help='also run arch/x86_64/ptracesib_user.c: the ptrace sequence of the Wine server on a sibling process')
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
BENCH = '/usr/bin/nexus-ipcbench'
started = time.time(); result = {'test': 'bench_ipc', 'label': args.label, 'smp': args.smp, 'ipc': {}, 'wine': None, 'passed': False}

s = io.Script(args.http_port, '-all')
s.mark('PHASE ipc'); s.run('ipc', 600, BENCH, 'ipc', str(args.rounds))
if args.ptrace:
    s.run('ptrace', 120, '/usr/bin/nexus-ptracesib', '3')
    s.run('ptstorm', 400, '/usr/bin/nexus-ptracesib', 'storm', str(args.storm))   # attach/detach as the Wine server does per GetThreadContext
if args.suspend:
    s.prefix(); s.mark('PHASE suspend')
    for bits in (64, 32): s.run('suspend%d' % bits, args.suspend + 120, io.WINE, '/home/nexus/wi/wisuspend%d.exe' % bits, str(args.suspend), '2')
if args.signals: s.run('signals', 300, '/usr/bin/nexus-sigunblock', '20')
if args.wine:
    s.prefix(); s.mark('PHASE wine')
    s.run('wexec', 900, BENCH, 'exec', str(args.wine_runs), io.WINE, 'cmd', '/c', 'exit')
s.finish()
script = s.text(); (WORK / 'wine-test.script').write_text(script)
vm = servers = None
try:
    files = io.tree_files(script)
    files['usr/bin/nexus-ipcbench'] = io.build_linux(WORK / 'bin', 'ipcbench_user.c', 'nexus-ipcbench')
    if args.signals: files['usr/bin/nexus-sigunblock'] = io.build_linux(WORK / 'bin', 'sigunblock_user.c', 'nexus-sigunblock')
    if args.suspend:
        for name, path in io.build_programs(WORK / 'bin', ['wisuspend']).items(): files['home/nexus/wi/' + name] = path
    if args.ptrace: files['usr/bin/nexus-ptracesib'] = io.build_linux(WORK / 'bin', 'ptracesib_user.c', 'nexus-ptracesib')
    servers = wine_host.HostServers(args.http_port, args.tcp_port)
    vm = io.IoVm(WORK, args.disk, files, args.qmp_port, args.accel, smp=args.smp, memory=args.memory, audio=None)
    result['accel'] = vm.accel; c = io.Conductor(vm, servers)
    vm.wait(r'AURORA READY', seconds=300); deadline = time.time() + 3000
    while time.time() < deadline:
        log = vm.text()
        if re.search(r'\[64\] WR DONE failures=\d+', log) or vm.proc.poll() is not None: break
        time.sleep(1)
    log = vm.text(); done = re.search(r'\[64\] WR DONE failures=(\d+)', log)
    text = c.output('ipc')
    for kind, pattern, rounds, average, worst in re.findall(r'IPCBENCH (\S+)\s+(\S+)\s+rounds=(\d+) us_per_round=([\d.]+) worst_us=(\d+)', text):
        result['ipc']['%s %s' % (kind, pattern)] = {'rounds': int(rounds), 'us': float(average), 'worst_us': int(worst)}
        print('IPC %-11s %-13s %8.1f us per round trip (worst %d us, %s rounds)' % (kind, pattern, float(average), int(worst), rounds), flush=True)
    if args.ptrace:
        for line in c.output('ptrace').splitlines(): print('PTRACE ' + line[:200], flush=True)
        storm = c.output('ptstorm'); result['ptrace_storm'] = 'PTRACESIB storm ok' in storm
        for line in storm.splitlines(): print('PTRACE ' + line[:240], flush=True)
    if args.suspend:
        for bits in (64, 32):
            lines = [l for l in c.output('suspend%d' % bits).splitlines() if l.startswith('WI ')]
            for line in lines[:2] + lines[-6:]: print('SUSPEND%d %s' % (bits, line[:220]), flush=True)
    if args.signals:
        for line in c.output('signals').splitlines()[-40:]: print('SIGNALS ' + line[:200], flush=True)
    if args.wine:
        text = c.output('wexec'); runs = [int(ms) for ms in re.findall(r'IPCBENCH exec run=\d+ ms=(\d+) status=0', text)]
        m = re.search(r'IPCBENCH exec summary [^\r\n]* min_ms=(\d+) avg_ms=(\d+)', text)
        result['wine'] = {'runs_ms': runs, 'min_ms': int(m.group(1)) if m else None, 'avg_ms': int(m.group(2)) if m else None}
        print('WINE `wine cmd /c exit`: %s ms; without the first: min %s, average %s' % (runs, result['wine']['min_ms'], result['wine']['avg_ms']), flush=True)
    kernel = [line for line in log.splitlines() if 'KERNEL_FAULT' in line]
    result['kernel_faults'] = kernel[:5]
    result['passed'] = bool(done) and len(result['ipc']) >= 12 and not kernel and (not args.wine or bool(result['wine'] and result['wine']['min_ms'])) and (not args.ptrace or result.get('ptrace_storm', False))
    if not result['passed']: print('guest log end:\n' + log[-1500:], flush=True)
finally:
    if vm: vm.close()
    if servers: servers.close()
    result['seconds'] = round(time.time() - started, 1)
    (WORK / 'result.json').write_text(json.dumps(result, indent=1) + '\n')
print('BENCH %s %s (%d s)' % ('DONE' if result['passed'] else 'INCOMPLETE', args.label, result['seconds']))
sys.exit(0 if result['passed'] else 1)
