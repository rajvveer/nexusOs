"""Interleaved A/B runs of tests/perf_desktop.py (perf3): alternate configurations so host-load drift hits both alike.

    python -I tests/perf_ab.py WORK --disk IMG --rounds 3 --config A="--cmdline blockio.faultlock" --config B="" [-- common args]
Each round runs every configuration once (order rotates); prints the per-config medians of the Chrome cold start
(enter -> window / page pixels) or of whatever --metric names (dotted path into a boot record)."""
from pathlib import Path
import argparse, json, shlex, statistics, subprocess, sys

HERE = Path(__file__).resolve().parent
parser = argparse.ArgumentParser()
parser.add_argument('work', type=Path)
parser.add_argument('--disk', type=Path, required=True)
parser.add_argument('--rounds', type=int, default=3)
parser.add_argument('--config', action='append', default=[], help='NAME="perf_desktop.py arguments"')
parser.add_argument('--metric', action='append', default=[], help='dotted path, e.g. chrome_start.enter_to_window_s')
options, common = parser.parse_known_args()
if common and common[0] == '--': common = common[1:]
metrics = options.metric or ['chrome_start.enter_to_window_s', 'chrome_start.enter_to_page_pixels_s']
configs = []
for c in options.config:
    name, _, args = c.partition('='); configs.append((name, args.split()))   # (not shlex: Windows paths keep their backslashes)
values = {name: {m: [] for m in metrics} for name, _ in configs}


def host_load(seconds=3.0):
    """Host CPU busy % over `seconds` (GetSystemTimes), measured before each run (other VMs on the host skew results)."""
    import ctypes, time
    from ctypes import wintypes
    def times():
        i, k, u = wintypes.FILETIME(), wintypes.FILETIME(), wintypes.FILETIME()
        ctypes.windll.kernel32.GetSystemTimes(ctypes.byref(i), ctypes.byref(k), ctypes.byref(u))
        v = lambda t: (t.dwHighDateTime << 32) | t.dwLowDateTime
        return v(i), v(k), v(u)
    a = times(); time.sleep(seconds); b = times()
    idle, total = b[0] - a[0], (b[1] - a[1]) + (b[2] - a[2])
    return round(100 * (1 - idle / total), 1) if total else None


def other_vms():
    """Other QEMU processes on the host (other agents' VMs, the user's emulator): their -smp counts, never touched."""
    try:
        out = subprocess.run(['powershell', '-NoProfile', '-Command',
                              "Get-CimInstance Win32_Process -Filter \"Name='qemu-system-x86_64.exe'\" | ForEach-Object { $_.CommandLine }"],
                             capture_output=True, text=True, timeout=30).stdout
    except (OSError, subprocess.SubprocessError): return None
    import re
    vms = [m.group(1) if (m := re.search(r'-smp\s+(\S+)', line)) else '1' for line in out.splitlines() if line.strip() and 'ws_perf3' not in line]
    return ','.join(vms) if vms else 'none'


def get(record, path):
    for part in path.split('.'):
        if not isinstance(record, dict) or part not in record: return None
        record = record[part]
    return record


for r in range(options.rounds):
    order = configs[r % len(configs):] + configs[:r % len(configs)]
    for name, args in order:
        work = options.work / f'{name}-{r}'
        command = [sys.executable, '-I', str(HERE / 'perf_desktop.py'), str(work), '--disk', str(options.disk), *common, *args]
        load = host_load(); values[name].setdefault('host_load_pct', []).append(load)
        vms = other_vms(); values[name].setdefault('other_vms_smp', []).append(vms)
        print('RUN', name, r, f'(host load {load} %, other VMs -smp: {vms})', ' '.join(command[3:]), flush=True)
        subprocess.run(command, stdout=(options.work / f'{name}-{r}.log').open('w') if options.work.mkdir(parents=True, exist_ok=True) is None else None, stderr=subprocess.STDOUT)
        try: result = json.loads((work / 'result.json').read_text())
        except (OSError, ValueError): print('  no result', flush=True); continue
        for boot in result['boots']:
            if boot.get('error'): print('  error', boot['error'][:300], flush=True)
            for m in metrics:
                v = get(boot, m)
                if isinstance(v, (int, float)): values[name][m].append(v)
        print('  ', {m: values[name][m][-1:] for m in metrics}, flush=True)
summary = {name: {m: ({'median': round(statistics.median(v), 3), 'values': v} if all(isinstance(x, (int, float)) for x in v) else {'values': v})
                  for m, v in ms.items() if v} for name, ms in values.items()}
(options.work / 'ab.json').write_text(json.dumps(summary, indent=1))
print('AB', json.dumps(summary), flush=True)
