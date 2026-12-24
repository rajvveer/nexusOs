"""Interleaved before/after runs for the big-kernel-lock split (lock3b, wave 3b).

    python -I tests/lock_ab.py WORK --base BASE_TREE [--new NEW_TREE] --disk DESKTOP_IMG [--rounds 2] [--smp 1,2,4]
        [--parts desktop,lockbench] [--boots idle,desktop,chrome,firefox] [--qmp-port 4900] [--http-port 9300]

Each round runs every part for base and new (the order alternates: base,new then new,base), so host-load drift hits both
alike: tests/perf_desktop.py (--perfprof: big-lock wait/hold per second per boot, Chrome start/loaded-page cursor
latency, Firefox start) and tests/test_x64_lockbench.py (--perfprof: per-call scalability, hackbench, make -j4 wall
times on every -smp value, BKL wait per phase). Host load is recorded with every run (tests/hostload.py) and runs never
start while D:\\nexustest\\wave3\\QUIET_HOST.txt exists (the lead's measurement window). WORK/ab.json holds every value
and the medians; a summary table is printed. --base/--new select the kernel images (out/ of that tree); the harness
programs come from this tree."""
from pathlib import Path
import argparse
import json
import statistics
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import hostload  # noqa: E402

parser = argparse.ArgumentParser()
parser.add_argument('work', type=Path)
parser.add_argument('--base', type=Path, required=True)
parser.add_argument('--new', type=Path, default=HERE.parent)
parser.add_argument('--disk', type=Path)
parser.add_argument('--rounds', type=int, default=2)
parser.add_argument('--smp', default='1,2,4')
parser.add_argument('--parts', default='desktop,lockbench')
parser.add_argument('--boots', default='idle,desktop,chrome,firefox')
parser.add_argument('--qmp-port', type=int, default=4900)
parser.add_argument('--http-port', type=int, default=9300)
options = parser.parse_args()
WORK = options.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
trees = {'base': options.base, 'new': options.new}


def wait_quiet():
    if hostload.quiet_window(): print('QUIET_HOST window: waiting', flush=True)
    while hostload.quiet_window(): time.sleep(60)


def get(record, path):
    for part in path.split('.'):
        if isinstance(record, dict) and part in record: record = record[part]
        elif isinstance(record, dict) and part.isdigit() and int(part) in record: record = record[int(part)]
        else: return None
    return record


def desktop_metrics(result):
    out = {}
    for boot in result.get('boots', []):
        kind = boot.get('kind'); load = (boot.get('host_load') or {}).get('mean_pct')
        if boot.get('error'): out[f'{kind}.error'] = boot['error'][:200]; continue
        out[f'{kind}.host_load_pct'] = load
        if kind in ('idle', 'desktop'):
            out[f'{kind}.bkl_wait_ms_per_s'] = get(boot, 'idle.bkl.wait_ms_per_s'); out[f'{kind}.bkl_hold_ms_per_s'] = get(boot, 'idle.bkl.hold_ms_per_s')
            out[f'{kind}.wakeups_per_s'] = get(boot, 'idle.wakeups_per_s')
        if kind == 'desktop':
            out['desktop.cursor_idle_p99_ms'] = get(boot, 'cursor_idle.hi_ms.p99')
        if kind == 'chrome':
            for k in ('enter_to_window_s', 'enter_to_page_pixels_s'): out[f'chrome.{k}'] = get(boot, f'chrome_start.{k}')
            out['chrome.start_bkl_wait_ms_per_s'] = get(boot, 'bkl_start.wait_ms_per_s'); out['chrome.start_bkl_hold_ms_per_s'] = get(boot, 'bkl_start.hold_ms_per_s')
            out['chrome.loaded_bkl_wait_ms_per_s'] = get(boot, 'bkl_loaded.wait_ms_per_s'); out['chrome.loaded_bkl_hold_ms_per_s'] = get(boot, 'bkl_loaded.hold_ms_per_s')
            for k in ('p50', 'p95', 'p99', 'max'): out[f'chrome.cursor_loaded_{k}_ms'] = get(boot, f'cursor_loaded.hi_ms.{k}')
            for k in ('p50', 'p99', 'max'): out[f'chrome.cursor_video_{k}_ms'] = get(boot, f'cursor_video.hi_ms.{k}')
        if kind == 'firefox':
            out['firefox.enter_to_window_s'] = get(boot, 'firefox_start.enter_to_window_s')
            out['firefox.start_bkl_wait_ms_per_s'] = get(boot, 'bkl_start.wait_ms_per_s')
    return out


def lockbench_metrics(result):
    out = {}
    for boot in result.get('boots', []):
        smp = boot['smp']; p = f'smp{smp}'
        out[f'{p}.ok'] = boot.get('ok'); out[f'{p}.host_load_pct'] = (boot.get('host_load') or {}).get('mean_pct')
        for k in ('pipe_s', 'socket_s'): out[f'{p}.hackbench_{k}'] = get(boot, f'hackbench.{k}')
        out[f'{p}.build_wall_s'] = get(boot, 'build.wall_s')
        for phase, v in (boot.get('bkl') or {}).items(): out[f'{p}.{phase}.bkl_wait_ms_per_s'] = v.get('wait_ms_per_s')
        for op, by in (boot.get('micro') or {}).items():
            top = max(by) if by else None
            if top is not None: out[f'{p}.micro.{op}.T{top}_ops_s'] = by[top]['ops_s']; out[f'{p}.micro.{op}.scale'] = by[top]['scale']
    return out


values = {}
def record(config, part, metrics):
    for k, v in metrics.items(): values.setdefault(f'{part}.{k}', {}).setdefault(config, []).append(v)
    summary = {}
    for k, by in sorted(values.items()):
        summary[k] = {}
        for c, vs in by.items():
            nums = [x for x in vs if isinstance(x, (int, float)) and not isinstance(x, bool)]
            summary[k][c] = {'median': round(statistics.median(nums), 3), 'values': vs} if nums and len(nums) == len(vs) else {'values': vs}
    (WORK / 'ab.json').write_text(json.dumps(summary, indent=1, default=str))
    return summary


summary = {}
for r in range(options.rounds):
    order = ['base', 'new'] if r % 2 == 0 else ['new', 'base']
    for part in options.parts.split(','):
        for config in order:
            wait_quiet()
            run = WORK / f'{part}-{config}-{r}'
            if part == 'desktop':
                command = [sys.executable, '-I', str(HERE / 'perf_desktop.py'), str(run), '--disk', str(options.disk), '--boots', options.boots, '--perfprof',
                           '--tree', str(trees[config]), '--qmp-port', str(options.qmp_port), '--http-port', str(options.http_port), '--label', config]
            else:
                command = [sys.executable, '-I', str(HERE / 'test_x64_lockbench.py'), str(run), '--tree', str(trees[config]), '--smp', options.smp,
                           '--perfprof', '--qmp-port', str(options.qmp_port), '--label', config]
            load = hostload.HostLoad().start(); t0 = time.perf_counter()
            print(time.strftime('%H:%M:%S'), 'RUN', part, config, r, flush=True)
            with (WORK / f'{part}-{config}-{r}.log').open('w') as log:
                code = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT).returncode
            host = load.summary(t0, exclude=str(run)); load.stop()
            try: result = json.loads((run / 'result.json').read_text())
            except (OSError, ValueError): print('  no result (exit %s)' % code, flush=True); continue
            metrics = desktop_metrics(result) if part == 'desktop' else lockbench_metrics(result)
            metrics['run_host_load_pct'] = host['mean_pct']; metrics['run_exit'] = code
            summary = record(config, part, metrics)
            print('  done exit', code, 'host load', host, flush=True)

print('\n%-62s %14s %14s' % ('metric (median)', 'base', 'new'))
for k, by in summary.items():
    cells = []
    for c in ('base', 'new'):
        v = by.get(c, {}); cells.append(str(v.get('median', v.get('values', ''))))
    print('%-62s %14s %14s' % (k[:62], cells[0][:14], cells[1][:14]))
print('AB DONE', WORK / 'ab.json', flush=True)
