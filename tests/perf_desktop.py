"""Desktop performance benchmark (perf3, wave 3): init -> desktop, idle, cursor latency, app cold starts, Chrome.

    python -I tests/perf_desktop.py WORK --disk DESKTOP_IMG [--boots desktop,chrome,firefox] [--repeat N]
        [--tree OTHER_TREE] [--smp N] [--accel auto|whpx|tcg] [--qmp-port 4850] [--http-port 9250] [--www DIR]

Every boot runs the launcher's machine (tests/perf_vm.py: q35, NVMe, e1000e, xHCI tablet, virtio-vga, -smp 4, WHPX) on
a throw-away overlay of DESKTOP_IMG (never written) with this tree's (or --tree's) Aurora staged as /sbin/init.
Boots:
  desktop  QEMU start -> serial markers ([64] TICK, LOADING /sbin/init, DESKTOP READY, AURORA READY); idle for
           --idle-seconds after --settle seconds: per-CPU wake-ups (tick.c idle entries) and interrupts read with QMP `xp`
           (no guest activity), QEMU host CPU %, MEMSTAT free memory; cursor latency on the idle desktop; cold start of
           Files, Terminal and System Settings through Spotlight (Ctrl+Space, name, Enter -> AURORA WINDOW); a window drag.
  chrome   Chrome cold start through Spotlight with a fresh profile (/tmp/nx-perf-profile on the overlay): Enter ->
           first window (AURORA WINDOW app=google-chrome), -> first contentful paint and load of a local HTTPS page
           (trusted by --ignore-certificate-errors-spki-list), -> page pixels on screen; cursor probes while it loads;
           cursor latency over the loaded page; scroll smoothness (page rAF intervals while the host sends wheel steps);
           1080p30 VP9 playback (decoded/dropped/presented fps) with cursor probes during playback.
  firefox  Firefox cold start through Spotlight -> first window.
Cursor latency = host input (QMP input-send-event to the USB tablet) -> first screendump showing the cursor's opaque
pixels at the new position (`hi`, includes up to one capture of overhead) and the end of the last capture without it
(`lo`); screendump cost is reported (`capture_ms`).
Results: WORK/result.json (+ per-boot folders with serial logs and screenshots). Exit status 0 when every boot ran.
"""
from pathlib import Path
import argparse
import base64
import datetime
import hashlib
import http.server
import ipaddress
import json
import math
import random
import re
import ssl
import statistics
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import perf_vm  # noqa: E402
import hostload  # noqa: E402  (lock3b: host CPU load during every boot)

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('work', type=Path)
parser.add_argument('--disk', type=Path, required=True)
parser.add_argument('--boots', default='desktop,chrome,firefox')
parser.add_argument('--repeat', type=int, default=1)
parser.add_argument('--tree', type=Path, default=ROOT)
parser.add_argument('--smp', type=int, default=None)
parser.add_argument('--accel', default='auto')
parser.add_argument('--qmp-port', type=int, default=4850)
parser.add_argument('--http-port', type=int, default=9250)
parser.add_argument('--www', type=Path, default=Path(r'D:\nexustest\wave3\ws_perf3_www'), help='folder with s_vp9_1080p30.webm (8 MB: the Chrome blob store refuses blobs above ~12 MB on a fresh profile)')
parser.add_argument('--settle', type=float, default=20)
parser.add_argument('--idle-seconds', type=float, default=30)
parser.add_argument('--probes', type=int, default=30)
parser.add_argument('--cmdline', default='')
parser.add_argument('--label', default='')
parser.add_argument('--irqchip', choices=('on', 'off'), help='override WHPX kernel-irqchip (experiments)')
parser.add_argument('--audio', action='store_true', help='chrome boot: capture a WebAudio 440 Hz tone with QEMU\'s wav backend and check it')
parser.add_argument('--cpu-extra', default='', help='append to the -cpu model, e.g. ,+x2apic (experiments)')
parser.add_argument('--startup-probes', action='store_true', help='cursor probes while Chrome starts (their screendumps hold QEMU\'s lock: not for cold-start timing)')
parser.add_argument('--sample', action='store_true', help='RIP sampling of every vCPU during Chrome startup (profile in the result)')
parser.add_argument('--perfprof', action='store_true', help='boot with perf.prof and report the in-kernel profile of the Chrome start')
parser.add_argument('--chrome-only-start', action='store_true', help='stop the chrome boot after the cold start (no loaded/scroll/video phases)')
options = parser.parse_args()
WORK = options.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)


def stats(values):
    v = sorted(x for x in values if x is not None)
    if not v: return None
    q = lambda p: v[min(len(v) - 1, max(0, math.ceil(p * len(v)) - 1))]
    return {'n': len(v), 'median': round(statistics.median(v), 2), 'p95': round(q(.95), 2), 'p99': round(q(.99), 2), 'max': round(v[-1], 2), 'min': round(v[0], 2)}


# ---------------- HTTPS test server (local, trusted by SPKI pin) ----------------
class Server:
    def __init__(self, port, www):
        from cryptography import x509
        from cryptography.x509.oid import NameOID
        from cryptography.hazmat.primitives import hashes, serialization
        from cryptography.hazmat.primitives.asymmetric import ec
        key = ec.generate_private_key(ec.SECP256R1()); now = datetime.datetime.now(datetime.timezone.utc)
        name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, 'NexusOS perf test')])
        cert = (x509.CertificateBuilder().subject_name(name).issuer_name(name).public_key(key.public_key())
                .serial_number(x509.random_serial_number()).not_valid_before(now - datetime.timedelta(days=1)).not_valid_after(now + datetime.timedelta(days=7))
                .add_extension(x509.SubjectAlternativeName([x509.IPAddress(ipaddress.ip_address('10.0.2.2'))]), critical=False)
                .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True).sign(key, hashes.SHA256()))
        spki = cert.public_key().public_bytes(serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo)
        self.spki = base64.b64encode(hashlib.sha256(spki).digest()).decode()
        (WORK / 'key.pem').write_bytes(key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
        (WORK / 'cert.pem').write_bytes(cert.public_bytes(serialization.Encoding.PEM))
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); context.load_cert_chain(WORK / 'cert.pem', WORK / 'key.pem')
        (WORK / 'key.pem').unlink()
        self.events = []; self.lock = threading.Lock(); self.command = 'wait'; self.cmd_event = threading.Condition(self.lock)
        page = (Path(__file__).resolve().parent / 'perf_page.html').read_bytes()
        server = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'
            def log_message(self, *a): pass
            def send(self, code, body, kind='text/plain'):
                self.send_response(code); self.send_header('content-type', kind); self.send_header('content-length', str(len(body)))
                self.send_header('cache-control', 'no-store'); self.end_headers(); self.wfile.write(body)
            def do_GET(self):
                server.record('get', self.path)
                if self.path.startswith('/perf.html'): return self.send(200, page, 'text/html; charset=utf-8')
                if self.path == '/cmd':
                    with server.cmd_event:
                        server.cmd_event.wait_for(lambda: server.command != 'wait', timeout=20)
                        c = server.command
                        if c != 'wait' and c != 'done': server.command = 'wait'
                    return self.send(200, c.encode())
                name = self.path.lstrip('/')
                if re.fullmatch(r'[A-Za-z0-9_.-]+\.(webm|mp4)', name) and (www / name).is_file():
                    return self.send(200, (www / name).read_bytes(), 'video/webm' if name.endswith('webm') else 'video/mp4')
                return self.send(404, b'not found')
            def do_POST(self):
                body = self.rfile.read(int(self.headers.get('content-length', 0)))
                try: message = json.loads(body)
                except ValueError: message = {'raw': body[:200].decode('latin1')}
                server.record('post', message); self.send(204, b'')

        class TLS(http.server.ThreadingHTTPServer):
            daemon_threads = True
            def get_request(self):
                peer, address = super().get_request(); peer.settimeout(60)
                return context.wrap_socket(peer, server_side=True), address
            def handle_error(self, request, client_address): pass
        self.http = TLS(('127.0.0.1', port), Handler)
        threading.Thread(target=self.http.serve_forever, daemon=True).start()

    def record(self, kind, data):
        with self.lock: self.events.append((time.perf_counter(), kind, data))

    def set_command(self, c):
        with self.cmd_event: self.command = c; self.cmd_event.notify_all()

    def wait_post(self, kind, after, seconds):
        end = time.perf_counter() + seconds
        while True:
            with self.lock:
                for t, k, d in self.events:
                    if t >= after and k == 'post' and d.get('kind') == kind: return t, d
            if time.perf_counter() >= end: return None
            time.sleep(.01)

    def close(self): self.set_command('done'); self.http.shutdown(); self.http.server_close()


# ---------------- cursor probes ----------------
class Cursor:
    """The cursor's opaque pixels, calibrated on screen: pixels around the hot spot that change when the cursor leaves
    and have the same colour at two different places (over different backgrounds)."""
    BOX = (-12, -12, 36, 44)

    def __init__(self, vm):
        self.vm = vm; self.sprite = None; self.capture_ms = []

    def region(self, x, y):
        x0, y0, x1, y1 = x + self.BOX[0], y + self.BOX[1], x + self.BOX[2], y + self.BOX[3]
        data, top, w = self.vm.rows(y0, y1)
        def pixel(px, py):
            if not (0 <= px < w) or not (top <= py < top + len(data) // (3 * w)): return None
            o = ((py - top) * w + px) * 3; return data[o:o + 3]
        return {(dx, dy): pixel(x + dx, y + dy) for dy in range(self.BOX[1], self.BOX[3]) for dx in range(self.BOX[0], self.BOX[2])}

    def calibrate(self, p1, p2, p3):
        vm = self.vm
        def at(p):
            vm.home(*p); time.sleep(.5); vm.screendump()
            return self.region(*p1), self.region(*p2), self.region(*p3)
        a1, a2, a3 = at(p1); b1, b2, b3 = at(p2); c1, c2, c3 = at(p3)
        s1 = {k: v for k, v in a1.items() if v is not None and v != b1[k]}      # cursor at p1 vs away
        s2 = {k: v for k, v in b2.items() if v is not None and v != c2[k]}      # cursor at p2 vs away
        self.sprite = {k: v for k, v in s1.items() if s2.get(k) == v}
        if len(self.sprite) < 40: raise AssertionError(f'cursor calibration found {len(self.sprite)} opaque pixels')
        self.pos = list(p3)
        return len(self.sprite)

    def visible(self, x, y):
        r = self.region(x, y)
        need = .9 * len(self.sprite)
        for ox, oy in ((0, 0), (-1, 0), (0, -1), (-1, -1), (1, 0), (0, 1)):   # +-1 px: tablet scaling rounds
            if sum(1 for (dx, dy), v in self.sprite.items() if r.get((dx + ox, dy + oy)) == v) >= need: return True
        return False

    def probe(self, x, y, timeout=5.0, on_capture=None):
        vm = self.vm; sent = time.perf_counter(); vm.abs_move(x, y); last_without = sent; captures = 0
        while True:
            a = time.perf_counter(); vm.screendump(); b = time.perf_counter(); captures += 1
            self.capture_ms.append((b - a) * 1000)
            if on_capture: on_capture(b)
            if self.visible(x, y):
                self.pos = [x, y]
                return {'to': [x, y], 'hi_ms': round((b - sent) * 1000, 2), 'lo_ms': round((last_without - sent) * 1000, 2), 'captures': captures}
            last_without = b
            if b - sent > timeout:
                self.pos = [x, y]
                return {'to': [x, y], 'hi_ms': None, 'lo_ms': round((last_without - sent) * 1000, 2), 'captures': captures, 'timeout': True}

    def series(self, n, area, pause=(.08, .25), seed=1):
        rnd = random.Random(seed); out = []
        x0, y0, x1, y1 = area
        for _ in range(n):
            time.sleep(rnd.uniform(*pause))
            while True:
                x, y = rnd.randrange(x0, x1), rnd.randrange(y0, y1)
                if abs(x - self.pos[0]) > 60 and abs(y - self.pos[1]) > 40: break
            out.append(self.probe(x, y))
        return out


def summarize_probes(rows):
    return {'hi_ms': stats([r['hi_ms'] for r in rows]), 'lo_ms': stats([r['lo_ms'] for r in rows if r.get('hi_ms') is not None]),
            'timeouts': sum(1 for r in rows if r.get('timeout'))}


# ---------------- boots ----------------
def chrome_args(server):
    return ('/home/nexus/Applications/chrome/opt/google/chrome/chrome\n--ozone-platform=wayland\n--disable-gpu\n--no-first-run\n'
            '--no-default-browser-check\n--ipc-connection-timeout=120\n--user-data-dir=/tmp/nx-perf-profile\n--autoplay-policy=no-user-gesture-required\n'
            f'--ignore-certificate-errors-spki-list={server.spki}\nhttps://10.0.2.2:{options.http_port}/perf.html\n')


def make_vm(name, files=None, audio=False):
    files = dict(files or {}); files['nexus/desktop.args'] = b'--aurora\n--stats\n'
    cmdline = ' '.join(x for x in (options.cmdline, 'perf.prof' if options.perfprof else '') if x)
    return perf_vm.PerfVm(WORK / name, options.disk, files=files, smp=options.smp, accel=options.accel, qmp_port=options.qmp_port,
                          cmdline=cmdline, tree=options.tree, irqchip=options.irqchip, cpu_extra=options.cpu_extra,
                          audio_wav=(WORK / name / 'audio.wav') if audio else None)


def boot_markers(vm):
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    return {k: (round(vm.mark_time(p), 3) if vm.mark_time(p) is not None else None) for k, p in
            (('kernel_tick_s', r'\[64\] TICK:'), ('init_exec_s', r'LOADING /sbin/init'), ('desktop_ready_s', r'\[64\] DESKTOP READY'),
             ('aurora_ready_s', r'\[64\] AURORA READY'))}


def spotlight_launch(vm, query, launch_pattern, window_pattern, seconds=120):
    """Ctrl+Space, query, Enter; returns (seconds from Enter to the AURORA WINDOW line, launch line seen)."""
    vm.tap('ctrl', 'spc'); time.sleep(.4); vm.type(query); time.sleep(.3)
    after = len(vm.text()); t_enter = vm.now(); vm.tap('ret')
    vm.wait(launch_pattern, after, seconds=20)
    vm.wait(window_pattern, after, seconds=seconds)
    t_window = vm.mark_time(window_pattern, t_enter)
    return round(t_window - t_enter, 3), t_enter


def close_focused(vm, child_seconds=60):
    after = len(vm.text()); vm.tap('alt', 'f4')
    try: vm.wait(r'AURORA CHILD EXIT', after, seconds=child_seconds); return True
    except TimeoutError: return False


def bkl_rates(report, seconds):
    """lock3b: big-kernel-lock wait/hold per second of a perfprof_report (the top entries by wait+hold)."""
    if not report or not seconds: return None
    t = report['bkl_total_ms']
    return {'seconds': round(seconds, 2), 'wait_ms_per_s': round(t['wait'] / seconds, 2), 'hold_ms_per_s': round(t['hold'] / seconds, 2),
            'acquires_per_s': round(t['acquires'] / seconds, 1),
            'top': [dict(e, wait_ms_per_s=round(e['wait_ms'] / seconds, 2), hold_ms_per_s=round(e['hold_ms'] / seconds, 2)) for e in report['bkl'][:12]]}


def idle_measure(vm, seconds):
    w0 = vm.wake_sources()
    p0 = vm.perfprof() if options.perfprof else None   # lock3b: the BKL profile of the idle window too
    c0 = vm.tick_counters(); h0 = vm.host_cpu(); s0 = len(vm.text()); t0 = time.perf_counter()
    time.sleep(seconds)
    c1 = vm.tick_counters(); h1 = vm.host_cpu(); dt = time.perf_counter() - t0
    w1 = vm.wake_sources()
    p1 = vm.perfprof() if options.perfprof else None
    wake = None
    if w0 and w1:
        wake = {k: round((w1['counts'][k] - w0['counts'][k]) / dt, 3) for k in w1['counts'] if w1['counts'][k] != w0['counts'][k]}
        wake['task_timer_owners'] = w1['task_comms']
    per_cpu = {}
    for cpu in c0:
        d = {k: round((c1[cpu][k] - c0[cpu][k]) / dt, 2) for k in ('idle_calls', 'idle_sleeps', 'irqs', 'events', 'local', 'resched', 'tlb', 'early', 'spun')}
        per_cpu[cpu] = d
    trace = vm.text()[s0:]
    free = [int(v) for v in re.findall(r'MEMSTAT free_kb=(\d+)', vm.text())]
    return {'seconds': round(dt, 1), 'wakeups_per_s': round(sum(d['idle_calls'] for d in per_cpu.values()), 2),
            'irqs_per_s': round(sum(d['irqs'] for d in per_cpu.values()), 2), 'per_cpu': per_cpu, 'bsp_wake_sources_per_s': wake,
            'host_cpu_pct': round(100 * (h1 - h0) / dt, 3), 'serial_lines': trace.count('\n'),
            'serial_line_kinds': sorted({m for m in re.findall(r'\[64\] ([A-Z]+)', trace)}),
            'mem_free_kb': free[-1] if free else None,
            'bkl': bkl_rates(vm.perfprof_report(p0, p1), dt) if p0 and p1 else None}


def desktop_boot(index, idle_only=False):
    vm = make_vm(f'desktop{index}')
    r = {'kind': 'idle' if idle_only else 'desktop'}
    try:
        r['boot'] = boot_markers(vm)
        time.sleep(options.settle)
        r['idle'] = idle_measure(vm, options.idle_seconds)
        if idle_only: return r
        cursor = Cursor(vm); r['cursor_pixels'] = cursor.calibrate((700, 420), (1250, 640), (980, 760))
        probes = cursor.series(options.probes, (300, 200, 1600, 850))
        r['cursor_idle'] = summarize_probes(probes); r['cursor_idle']['samples'] = probes
        apps = {}
        for query, name, app_id in (('files', 'files', 'nexus.files'), ('terminal', 'terminal', 'nexus.terminal'), ('settings', 'settings', 'nexus.settings')):
            try:
                took, _ = spotlight_launch(vm, query, rf'AURORA LAUNCH app={name} ', rf'AURORA WINDOW app={re.escape(app_id)} ')
                time.sleep(1.5); vm.shot(f'app-{name}')
                apps[name] = {'enter_to_window_s': took, 'closed': close_focused(vm)}
            except (TimeoutError, AssertionError) as error:
                apps[name] = {'error': str(error)[:300]}
            time.sleep(1.5)
        r['apps'] = apps
        r['drag'] = window_drag(vm, cursor)
        r['aurora_stats'] = re.findall(r'\[64\] AURORA STATS [^\n]*', vm.text())[-6:]
    finally:
        vm.close()
    return r


def window_drag(vm, cursor):
    """Terminal again (warm): drag its title bar in 12 steps of 40 px; per step, host latency until the title bar's
    left edge pixels show at the new place."""
    try:
        took, t_enter = spotlight_launch(vm, 'terminal', r'AURORA LAUNCH app=terminal ', r'AURORA WINDOW app=nexus\.terminal ')
    except (TimeoutError, AssertionError) as error:
        return {'error': str(error)[:300]}
    line = [l for t, l in vm.marks if t >= t_enter and 'AURORA WINDOW app=nexus.terminal ' in l][-1]
    x, y = (int(v) for v in re.search(r' x=(-?\d+) y=(-?\d+)', line).groups())
    time.sleep(1.5); vm.screendump(); image = vm.image(); image.save(vm.work / 'drag-before.png')
    # the frame's window buttons (top-left of the title bar) identify where the window is drawn
    buttons = {(dx, dy): bytes(image.getpixel((x + dx, y + dy))) for dx in range(6, 66) for dy in range(6, 24)}
    def window_at(wx, wy):
        data, top, w = vm.rows(wy + 6, wy + 24); hits = 0
        for (dx, dy), v in buttons.items():
            o = ((wy + dy - top) * w + wx + dx) * 3
            if 0 <= wx + dx < w and data[o:o + 3] == v: hits += 1
        return hits >= .9 * len(buttons)
    grab = (x + 300, y + 14)   # the title bar (28 px tall above the client area)
    steps = []
    vm.home(*grab); time.sleep(.3); vm.button('left', True); time.sleep(.2)
    px, py, wx, wy = grab[0], grab[1], x, y
    for i in range(16):
        dx, dy = (36, 18) if i % 2 == 0 else (36, -10)
        px, py, wx, wy = px + dx, py + dy, wx + dx, wy + dy
        sent = time.perf_counter(); vm.abs_move(px, py); seen_cursor = seen_window = None; last = sent
        while time.perf_counter() - sent < 3:
            vm.screendump(); b = time.perf_counter()
            if seen_cursor is None and cursor.visible(px, py): seen_cursor = (b - sent) * 1000
            if seen_window is None and window_at(wx, wy): seen_window = ((b - sent) * 1000, (last - sent) * 1000)
            if seen_cursor is not None and seen_window is not None: break
            last = b
        steps.append({'to': [px, py], 'cursor_hi_ms': round(seen_cursor, 2) if seen_cursor else None,
                      'hi_ms': round(seen_window[0], 2) if seen_window else None, 'lo_ms': round(seen_window[1], 2) if seen_window else None,
                      'timeout': seen_window is None})
        time.sleep(.05)
    vm.button('left', False); time.sleep(.5); cursor.pos = [px, py]
    vm.screendump(); vm.image().save(vm.work / 'drag-after.png')
    close_focused(vm)
    out = summarize_probes(steps); out['samples'] = steps; out['window_first_s'] = took
    out['cursor_hi_ms'] = stats([s['cursor_hi_ms'] for s in steps])
    return out


def tone_phase(server, r):
    """A 440 Hz WebAudio tone for 8 s, captured by QEMU's wav backend (audio_capture_check after the VM is closed)."""
    time.sleep(1); t = time.perf_counter(); server.set_command('tone:8')
    ph = server.wait_post('phase', t, 30); res = server.wait_post('result', t, 40)
    r['tone'] = {'phase': ph[1]['data'] if ph else None, 'result': res[1]['data'].get('tone') if res else None}


def audio_capture_check(vm, r):
    if not (options.audio and (vm.work / 'audio.wav').exists()): return
    wav_check = perf_vm.module('perf_wav_check', ROOT / 'arch/x86_64/wav_check.py')
    try:
        report = wav_check.analyze(vm.work / 'audio.wav')
        r['audio_capture'] = [{k: s[k] for k in ('start_s', 'duration_s', 'frequency_hz', 'dropout_windows_10ms', 'silence_runs_over_1ms',
                                                'longest_silence_ms', 'discontinuities')} for s in report['segments'] if s['duration_s'] >= 0.3]
    except Exception as error:   # noqa: BLE001
        r['audio_capture'] = {'error': str(error)[:300]}
    (vm.work / 'audio.wav').unlink(missing_ok=True)


def chrome_boot(index, server):
    vm = make_vm(f'chrome{index}', {'nexus/chrome-desktop.args': chrome_args(server).encode()}, audio=options.audio)
    r = {'kind': 'chrome'}
    try:
        r['boot'] = boot_markers(vm)
        time.sleep(options.settle)
        cursor = Cursor(vm); r['cursor_pixels'] = cursor.calibrate((700, 420), (1250, 640), (980, 760))
        server.set_command('wait')
        start_events = time.perf_counter()
        vm.tap('ctrl', 'spc'); time.sleep(.4); vm.type('chrome'); time.sleep(.3)
        snap_enter = vm.perfprof() if options.perfprof else None
        after = len(vm.text()); t_enter_host = time.perf_counter(); t_enter = vm.now(); vm.tap('ret')
        probes = []; page_on_screen = None; window = None; fcp = load = None
        banner = bytes((0x12, 0xA4, 0xB7)) * 8
        def page_check(_):
            nonlocal page_on_screen
            if page_on_screen is None and window is not None:
                with vm.frame.open('rb') as f: data = f.read()
                if data.count(banner) > 200: page_on_screen = time.perf_counter()
        deadline = time.perf_counter() + 180; rnd = random.Random(7)
        if options.sample: vm.start_sampler()
        snap_window = None
        while time.perf_counter() < deadline:
            vm.check()
            if window is None:
                tw = vm.mark_time(r'AURORA WINDOW app=google-chrome ', t_enter)
                if tw is not None:
                    window = tw - t_enter
                    if options.perfprof: snap_window = vm.perfprof()
            if fcp is None: fcp = server.wait_post('fcp', start_events, 0)
            if load is None: load = server.wait_post('load', start_events, 0)
            if page_on_screen and load: break
            if options.startup_probes:
                # a probe every ~300 ms while Chrome starts: the wallpaper strip beside the dock, below any window
                # (Aurora's own arrow there; over Chrome's window the cursor is Chrome's)
                x, y = (rnd.randrange(40, 660), rnd.randrange(1012, 1066)) if len(probes) % 2 else (rnd.randrange(1250, 1890), rnd.randrange(1012, 1066))
                p = cursor.probe(x, y, timeout=10, on_capture=page_check); p['after_enter_s'] = round(time.perf_counter() - t_enter_host, 2)
                p['phase'] = 'before_window' if window is None else 'loading'
                probes.append(p); time.sleep(.25)
            else:
                if window is not None: vm.screendump(); page_check(None)
                time.sleep(.1)
        if options.perfprof:
            snap_page = vm.perfprof()
            r['perfprof'] = {'to_window': vm.perfprof_report(snap_enter, snap_window), 'window_to_page': vm.perfprof_report(snap_window, snap_page)}
            r['bkl_start'] = bkl_rates(vm.perfprof_report(snap_enter, snap_page), time.perf_counter() - t_enter_host)   # lock3b
        if options.sample:
            samples = vm.stop_sampler(); te = t_enter
            r['startup_profile'] = {'to_window': vm.profile(samples, te, te + (window or 0)),
                                    'window_to_page': vm.profile(samples, te + (window or 0), te + (page_on_screen - t_enter_host if page_on_screen else 1e9))}
        r['chrome_start'] = {'enter_to_window_s': round(window, 3) if window is not None else None,
                             'enter_to_fcp_s': round(fcp[0] - t_enter_host, 3) if fcp else None,
                             'enter_to_load_s': round(load[0] - t_enter_host, 3) if load else None,
                             'enter_to_page_pixels_s': round(page_on_screen - t_enter_host, 3) if page_on_screen else None}
        r['cursor_startup'] = summarize_probes(probes); r['cursor_startup']['samples'] = probes
        with server.lock:
            r['server_events'] = [[round(t - t_enter_host, 3), k, d if isinstance(d, str) else d.get('kind')] for t, k, d in server.events if t >= start_events][:60]
        if not (page_on_screen and load): raise AssertionError('Chrome page did not complete: ' + json.dumps(r['chrome_start']))
        time.sleep(2); vm.screendump(); image = vm.image(); image.save(vm.work / 'chrome-page.png')
        if options.chrome_only_start:
            if options.audio: tone_phase(server, r)
            r['chrome_closed'] = close_focused(vm); vm.close(); audio_capture_check(vm, r); return r
        # Keep the original launch geometry and startup timings. Only the subsequent page probes need a wide window.
        r['initial_page_box'] = page_box(image)
        area = page_probe_area(r['initial_page_box'])
        if area is None:
            vm.tap('esc'); time.sleep(.3)   # dismiss Chrome's update bubble if it covers the banner
            vm.tap('meta_l', 'up')          # Aurora: maximize the focused window
            deadline = time.perf_counter() + 15
            previous = None
            while True:
                vm.check(); time.sleep(.3); vm.screendump(); image = vm.image()
                box = page_box(image); area = page_probe_area(box)
                if area and box == previous: break   # wait for Chrome to repaint after the configure
                if time.perf_counter() >= deadline:
                    image.save(vm.work / 'chrome-probes.png')
                    raise AssertionError(f'no stable Chrome page margin after maximize: banner box {box}')
                previous = box
            image.save(vm.work / 'chrome-probes.png')
        else:
            box = r['initial_page_box']
        r['page_box'] = box
        r['page_probe_area'] = area
        # over the page the cursor is Chrome's (wl_pointer.set_cursor): calibrate its opaque pixels there
        cursor = Cursor(vm); cursor.capture_ms = []
        cx, cy = (area[0] + area[2]) // 2, (area[1] + area[3]) // 2
        r['page_cursor_pixels'] = cursor.calibrate((area[0] + 40, cy - 60), (area[2] - 40, cy + 60), (cx, area[1] + 20))
        snap_loaded = vm.perfprof() if options.perfprof else None
        t_loaded = time.perf_counter()
        r['cursor_loaded'] = summarize_probes(cursor.series(options.probes, area, seed=3))
        if options.perfprof:
            r['perfprof']['loaded'] = vm.perfprof_report(snap_loaded, vm.perfprof())
            r['bkl_loaded'] = bkl_rates(r['perfprof']['loaded'], time.perf_counter() - t_loaded)   # lock3b
        # scroll: page measures rAF intervals for 5 s while the host sends one wheel notch every 40 ms
        vm.home((area[0] + area[2]) // 2, (area[1] + area[3]) // 2); time.sleep(.3)
        t = time.perf_counter(); server.set_command('scroll')
        if server.wait_post('phase', t, 20):
            end = time.perf_counter() + 5
            while time.perf_counter() < end: vm.button('wheel-down', True); vm.button('wheel-down', False); time.sleep(.04)
        res = server.wait_post('result', t, 30); r['scroll'] = res[1]['data'].get('scroll') if res else None
        # 1080p30 VP9 for 15 s (the video stage covers the page's top-left 960x540), cursor probes beside it
        time.sleep(1); t = time.perf_counter(); server.set_command('video:s_vp9_1080p30.webm:15')
        if server.wait_post('phase', t, 60):
            r['cursor_video'] = summarize_probes(cursor.series(min(options.probes, 30), area, seed=5))
        res = server.wait_post('result', t, 60); r['video'] = res[1]['data'].get('video') if res else None
        if r['video'] and r['video'].get('playError'):   # Chrome's known flaky "no supported source" for VP9 1080p blobs: H.264 720p instead
            time.sleep(1); t = time.perf_counter(); server.set_command('video:h264_720p30.mp4:15')
            if server.wait_post('phase', t, 60): r['cursor_video'] = summarize_probes(cursor.series(min(options.probes, 30), area, seed=6))
            res = server.wait_post('result', t, 60); r['video_fallback'] = res[1]['data'].get('video') if res else None
        if options.audio: tone_phase(server, r)
        r['chrome_closed'] = close_focused(vm)
        r['aurora_stats'] = re.findall(r'\[64\] AURORA STATS [^\n]*', vm.text())[-8:]
        r['capture_ms'] = stats(cursor.capture_ms)
    finally:
        vm.close()
    audio_capture_check(vm, r)
    return r


def page_box(image):
    """Bounding box of the banner colour (the page's top edge) extended to the bottom of the window area."""
    w, h = image.size; px = image.load(); xs = []; ys = []
    for y in range(0, h, 4):
        for x in range(0, w, 8):
            if px[x, y] == (0x12, 0xA4, 0xB7): xs.append(x); ys.append(y)
    if not xs: return None
    return (min(xs), min(ys), max(xs), min(h - 80, max(ys) + 800))


def page_probe_area(box):
    # Keep the probe on the page's plain right margin beyond main (x=48, max-width=1500) and the 960x540 video.
    if not box: return None
    left, top, right, bottom = box
    x0, y0, x1, y1 = max(left + 1600, right - 280), top + 220, right - 40, bottom - 80
    # Room for all three calibration points and a move >60 px horizontally and >40 vertically even from the middle.
    if x1 - x0 < 160 or y1 - y0 < 200: return None
    return x0, y0, x1, y1


def firefox_boot(index):
    vm = make_vm(f'firefox{index}')
    r = {'kind': 'firefox'}
    try:
        r['boot'] = boot_markers(vm)
        time.sleep(options.settle)
        p0 = vm.perfprof() if options.perfprof else None; t0 = time.perf_counter()
        took, _ = spotlight_launch(vm, 'firefox', r'AURORA LAUNCH app=firefox ', r'AURORA WINDOW app=firefox', seconds=180)
        r['firefox_start'] = {'enter_to_window_s': took}
        if p0: r['perfprof'] = {'to_window': vm.perfprof_report(p0, vm.perfprof())}; r['bkl_start'] = bkl_rates(r['perfprof']['to_window'], time.perf_counter() - t0)
        time.sleep(3); vm.shot('firefox')
        r['firefox_closed'] = close_focused(vm)
    finally:
        vm.close()
    return r


def main():
    results = {'label': options.label, 'tree': str(options.tree), 'disk': str(options.disk), 'started': time.strftime('%Y-%m-%d %H:%M:%S'), 'boots': []}
    server = Server(options.http_port, options.www) if 'chrome' in options.boots else None
    failures = 0
    load = hostload.HostLoad().start()
    try:
        for i in range(options.repeat):
            for kind in options.boots.split(','):
                print('BOOT', kind, i, flush=True)
                mark = load.mark()
                try:
                    r = (desktop_boot(i) if kind == 'desktop' else desktop_boot(i, idle_only=True) if kind == 'idle' else
                         chrome_boot(i, server) if kind == 'chrome' else firefox_boot(i))
                except Exception as error:   # noqa: BLE001 - keep the other boots' numbers
                    failures += 1; r = {'kind': kind, 'error': f'{type(error).__name__}: {error}'[:2000]}
                r['repeat'] = i; r['host_load'] = load.summary(mark, exclude=str(WORK)); results['boots'].append(r)
                print(json.dumps({k: v for k, v in r.items() if k not in ('cursor_idle', 'cursor_startup', 'drag')}, default=str)[:3000], flush=True)
                (WORK / 'result.json').write_text(json.dumps(results, indent=1, default=str))
    finally:
        load.stop()
        if server: server.close()
    print('PERF DONE failures=%d result=%s' % (failures, WORK / 'result.json'), flush=True)
    return 1 if failures else 0


if __name__ == '__main__':
    raise SystemExit(main())
