"""Quiet-host re-take of the wave-3 headline numbers (perf3): base vs a tree, interleaved, medians of --rounds runs.

    python -I tests/perf_quiet_retake.py --tree TREE --base BASE_TREE --work WORK --disk DESKTOP.img [--rounds 3]
        [--qmp-port 4850] [--http-port 9250] [--force]

TREE and BASE_TREE are built NexusOS trees (arch/x86_64/out: nexus64.img, kernel.elf, desktop.elf, aurora_app.elf); DESKTOP.img
is a desktop disk copy with Chrome and Firefox (never written: every boot runs a qcow2 overlay). The base runs with
kernel-irqchip=off (its launcher), TREE as this tree's launcher runs it (tests/perf_vm.py: desktop_cpu_options(launcher=True),
unthrottled). Before starting it refuses (unless --force) while D:\\nexustest\\wave3\\SOAK_RUNNING.txt exists or another NexusOS
QEMU runs - detected by command-line markers (nexus64.img, desktop64.img, NexusOS, nexus-root); other QEMUs such as the
user's Android emulator are ignored and nothing is ever stopped. Host load and the other QEMUs are recorded before each run.
Each round boots, per configuration (order rotating): chrome (Spotlight Enter -> first window / local HTTPS page; cursor
p99 over the loaded page), firefox (first window) and idle (wake-ups/s and host CPU % of the idle desktop after a 40 s
settle). Prints a table and writes WORK/retake.json (perf_ab.py's ab.json per batch in WORK/ab)."""
from pathlib import Path
import argparse, json, re, statistics, subprocess, sys

HERE = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--tree', type=Path, required=True)
parser.add_argument('--base', type=Path, required=True)
parser.add_argument('--work', type=Path, required=True)
parser.add_argument('--disk', type=Path, required=True)
parser.add_argument('--rounds', type=int, default=3)
parser.add_argument('--qmp-port', type=int, default=4850)
parser.add_argument('--http-port', type=int, default=9250)
parser.add_argument('--force', action='store_true', help='run although the host is not quiet')
args = parser.parse_args()
args.work.mkdir(parents=True, exist_ok=True)
SOAK = Path(r'D:\nexustest\wave3\SOAK_RUNNING.txt')
MARKERS = ('nexus64.img', 'desktop64.img', 'nexusos', 'nexus-root', 'nexus perf')


def qemus():
    out = subprocess.run(['powershell', '-NoProfile', '-Command',
                          "Get-CimInstance Win32_Process | Where-Object { $_.Name -like 'qemu-system-*' } | "
                          "ForEach-Object { \"$($_.ProcessId)`t$($_.CommandLine)\" }"], capture_output=True, text=True, timeout=60).stdout
    rows = [line.split('\t', 1) for line in out.splitlines() if '\t' in line]
    nexus = [(pid, cmd) for pid, cmd in rows if any(m in cmd.lower() for m in MARKERS)]
    return nexus, len(rows) - len(nexus)


problems = []
if SOAK.exists(): problems.append(f'{SOAK} exists (stab3 soak running): ' + SOAK.read_text(errors='replace').strip()[:200])
nexus, others = qemus()
for pid, cmd in nexus:
    smp = re.search(r'-smp\s+(\S+)', cmd)
    problems.append(f'another NexusOS QEMU runs: pid {pid}, -smp {smp.group(1) if smp else 1}')
print(f'host check: {len(nexus)} NexusOS QEMU(s), {others} other QEMU(s) (ignored, e.g. the Android emulator)', flush=True)
if problems:
    for p in problems: print('  NOT QUIET:', p, flush=True)
    if not args.force: raise SystemExit('the host is not quiet (use --force to measure anyway; the numbers are then tagged as loaded)')

common = ['--qmp-port', str(args.qmp_port), '--http-port', str(args.http_port)]
configs = ['--config', f'base=--tree {args.base} --irqchip off', '--config', f'tree=--tree {args.tree}']
batches = {
    'chrome': (['chrome_start.enter_to_window_s', 'chrome_start.enter_to_page_pixels_s', 'cursor_loaded.hi_ms.p99', 'cursor_loaded.hi_ms.max'],
               ['--boots', 'chrome', '--settle', '10', '--probes', '30']),
    'firefox': (['firefox_start.enter_to_window_s'], ['--boots', 'firefox', '--settle', '10']),
    'idle': (['idle.wakeups_per_s', 'idle.host_cpu_pct', 'boot.aurora_ready_s'], ['--boots', 'idle', '--settle', '40', '--idle-seconds', '30']),
}
results = {}
for name, (metrics, boot_args) in batches.items():
    work = args.work / 'ab' / name
    command = [sys.executable, '-I', str(HERE / 'perf_ab.py'), str(work), '--disk', str(args.disk), '--rounds', str(args.rounds), *configs,
               *[x for m in metrics for x in ('--metric', m)], '--', *boot_args, *common]
    print('BATCH', name, flush=True)
    subprocess.run(command, check=False)
    try: results[name] = json.loads((work / 'ab.json').read_text())
    except (OSError, ValueError): results[name] = {}

rows = []
for name, (metrics, _) in batches.items():
    for m in metrics + ['host_load_pct', 'other_vms_smp']:
        cells = []
        for config in ('base', 'tree'):
            v = results.get(name, {}).get(config, {}).get(m)
            cells.append('-' if not v else (f"{v['median']} {v['values']}" if 'median' in v else str(v['values'])))
        rows.append((f'{name}: {m}', *cells))
width = max(len(r[0]) for r in rows)
print(f"\n{'metric':<{width}}  base (median [runs])  |  tree (median [runs])")
for r in rows: print(f'{r[0]:<{width}}  {r[1]}  |  {r[2]}')
(args.work / 'retake.json').write_text(json.dumps({'quiet': not problems, 'problems': problems, 'results': results}, indent=1))
print('\nRETAKE', 'quiet host' if not problems else 'LOADED host (--force)', '->', args.work / 'retake.json', flush=True)
