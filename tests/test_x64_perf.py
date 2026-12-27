"""Performance regression gate (perf3, wave 3): runs tests/perf_desktop.py on the launcher's machine and checks its
numbers against limits.

    python -I tests/test_x64_perf.py WORK --disk DESKTOP_IMG [--cases idle,desktop,chrome] [--strict]
        [--qmp-port 4850] [--http-port 9250] [--irqchip on|off]

Cases (each one boot of a throw-away overlay of DESKTOP_IMG, which is never written):
  idle     the desktop after 45 s (the network has been quiet for 30 s): wake-ups/s of all CPUs (tick.c idle entries,
           read with QMP), the boot CPU's wake-up sources (tick.c tick_wake_sources: no periodic network or safety-cap
           wake-ups), the QEMU process's host CPU.
  desktop  cursor latency on the idle desktop (QMP tablet input -> first screendump with the cursor at its new place),
           Files/Terminal/System Settings cold start (Spotlight Enter -> first window), a window drag (frame follows).
  chrome   Chrome cold start with a fresh profile (Enter -> first window -> first HTTPS page painted, local server pinned
           by --ignore-certificate-errors-spki-list), cursor latency while it starts, on the loaded page and during video,
           scroll smoothness, 1080p VP9 (720p H.264 when Chrome refuses the VP9 blob) and a WebAudio tone captured by QEMU's
           wav backend (no dropouts, no discontinuities).
Default limits tolerate a busy host (other VMs); --strict applies the wave-3 targets (Chrome window <= 4 s, page <= 6 s,
cursor p99 <= 20 ms and max <= 50 ms, idle <= 5 wake-ups/s and <= 3 % host CPU). Latencies are host-observed and include
one screendump (~7 ms) of measurement overhead."""
from pathlib import Path
import argparse, json, subprocess, sys

HERE = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('work', type=Path)
parser.add_argument('--disk', type=Path, required=True)
parser.add_argument('--cases', default='idle,desktop,chrome')
parser.add_argument('--strict', action='store_true')
parser.add_argument('--qmp-port', type=int, default=4850)
parser.add_argument('--http-port', type=int, default=9250)
parser.add_argument('--irqchip', choices=('on', 'off'))
options = parser.parse_args()
WORK = options.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
S = options.strict
LIMITS = {   # (default, strict); defaults: this tree measured 5.4-9.8 s / 6.1-10.9 s / 49-338 ms with 5-6 other VMs on the host, base 10.5-40 s
    'idle_wakeups_per_s': (5, 5), 'idle_network_wakes_per_s': (0.5, 0.2), 'idle_host_cpu_pct': (5, 3),
    'cursor_idle_p99_ms': (40, 20), 'cursor_idle_max_ms': (100, 50), 'app_window_s': (2, 1), 'drag_p95_ms': (60, 34),
    'chrome_window_s': (10, 4), 'chrome_page_s': (12, 6), 'cursor_startup_max_ms': (500, 50), 'cursor_loaded_p99_ms': (250, 20),
    'cursor_video_p99_ms': (150, 20), 'video_decoded_fps': (20, 27), 'scroll_fps': (40, 55)}
limit = lambda name: LIMITS[name][1 if S else 0]
failures, report = [], {}


def check(name, value, ok):
    report[name] = value
    print(('PASS ' if ok else 'FAIL ') + f'{name} = {value} (limit {limit(name) if name in LIMITS else "-"})', flush=True)
    if not ok: failures.append(name)


def run(case, boots, extra):
    work = WORK / case
    command = [sys.executable, '-I', str(HERE / 'perf_desktop.py'), str(work), '--disk', str(options.disk), '--boots', boots,
               '--qmp-port', str(options.qmp_port), '--http-port', str(options.http_port), *extra]
    if options.irqchip: command += ['--irqchip', options.irqchip]
    print('RUN', ' '.join(command[2:]), flush=True)
    p = subprocess.run(command, capture_output=True, text=True, errors='replace')
    (WORK / f'{case}.log').write_text(p.stdout + '\n--- stderr ---\n' + p.stderr, errors='replace')
    try: boot = json.loads((work / 'result.json').read_text())['boots'][0]
    except (OSError, ValueError, IndexError, KeyError): boot = {'error': 'no result: ' + (p.stdout + p.stderr)[-1500:]}
    if boot.get('error'): failures.append(case); print(f'FAIL {case}: {boot["error"][:1500]}', flush=True)
    return boot


cases = options.cases.split(',')
if 'idle' in cases:
    b = run('idle', 'idle', ['--settle', '45', '--idle-seconds', '30'])
    if not b.get('error'):
        i = b['idle']; wake = i.get('bsp_wake_sources_per_s') or {}
        check('idle_wakeups_per_s', i['wakeups_per_s'], i['wakeups_per_s'] <= limit('idle_wakeups_per_s'))
        check('idle_network_wakes_per_s', wake.get('network', 0), wake.get('network', 0) <= limit('idle_network_wakes_per_s'))
        check('idle_host_cpu_pct', i['host_cpu_pct'], i['host_cpu_pct'] <= limit('idle_host_cpu_pct'))
        report['idle_detail'] = {'per_cpu': i['per_cpu'], 'wake_sources': wake, 'mem_free_kb': i.get('mem_free_kb'), 'boot': b.get('boot')}
if 'desktop' in cases:
    b = run('desktop', 'desktop', ['--settle', '10', '--idle-seconds', '10', '--probes', '40'])
    if not b.get('error'):
        c = b['cursor_idle']['hi_ms']
        check('cursor_idle_p99_ms', c['p99'], c['p99'] <= limit('cursor_idle_p99_ms') and not b['cursor_idle']['timeouts'])
        check('cursor_idle_max_ms', c['max'], c['max'] <= limit('cursor_idle_max_ms'))
        for name, app in b['apps'].items():
            took = app.get('enter_to_window_s')
            check(f'app_window_s[{name}]', took, took is not None and took <= limit('app_window_s') and app.get('closed'))
        d = b.get('drag') or {}
        hi = (d.get('hi_ms') or {}).get('p95')
        check('drag_p95_ms', hi, hi is not None and hi <= limit('drag_p95_ms') and not d.get('timeouts'))
        report['boot'] = b.get('boot')
if 'chrome' in cases:
    b = run('chrome', 'chrome', ['--settle', '10', '--probes', '30', '--startup-probes', '--audio'])
    if not b.get('error'):
        s = b['chrome_start']
        check('chrome_window_s', s['enter_to_window_s'], s['enter_to_window_s'] is not None and s['enter_to_window_s'] <= limit('chrome_window_s'))
        check('chrome_page_s', s['enter_to_page_pixels_s'], s['enter_to_page_pixels_s'] is not None and s['enter_to_page_pixels_s'] <= limit('chrome_page_s'))
        for key, lim in (('cursor_startup', 'cursor_startup_max_ms'), ('cursor_loaded', 'cursor_loaded_p99_ms'), ('cursor_video', 'cursor_video_p99_ms')):
            c = (b.get(key) or {}).get('hi_ms') or {}
            value = c.get('max' if lim.endswith('max_ms') else 'p99')
            check(lim, value, value is not None and value <= limit(lim) and not (b.get(key) or {}).get('timeouts'))
        sc = b.get('scroll') or {}
        check('scroll_fps', sc.get('fps'), (sc.get('fps') or 0) >= limit('scroll_fps'))
        v = b.get('video_fallback') if (b.get('video') or {}).get('playError') else b.get('video')
        fps = (v or {}).get('decoded_fps')
        check('video_decoded_fps', fps, (fps or 0) >= limit('video_decoded_fps'))
        audio = b.get('audio_capture')
        tone = [a for a in audio if abs(a['frequency_hz'] - 440) < 3] if isinstance(audio, list) else []
        clean = len(tone) == 1 and tone[0]['duration_s'] >= 7 and not tone[0]['dropout_windows_10ms'] and not tone[0]['discontinuities'] and not tone[0]['silence_runs_over_1ms']
        check('audio_tone_clean', audio, clean)
(WORK / 'report.json').write_text(json.dumps({'strict': S, 'failures': failures, 'report': report}, indent=1, default=str))
print(('PERF PASS' if not failures else 'PERF FAIL ' + ', '.join(failures)), f'({WORK / "report.json"})', flush=True)
raise SystemExit(1 if failures else 0)
