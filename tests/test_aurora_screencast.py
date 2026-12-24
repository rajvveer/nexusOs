"""Screen sharing on Aurora end to end: a browser's getDisplayMedia() -> xdg-desktop-portal (Debian's frontend) ->
xdg-desktop-portal-aurora's ScreenCast (arch/x86_64/nexus_screencast.c) -> Aurora's consent dialog (aurora-app
screenshare) -> ext-image-copy-capture-v1 (aurora_screencopy.c) -> a PipeWire stream -> the browser's video track.

    python -I tests/test_aurora_screencast.py [--browser chrome|firefox] [--source screen|window] [--work DIR]
           [--disk DESKTOP64.img] [--port 9240] [--qmp-port 4840] [--smp 2] [--gpu [--memfd]] [--gpu-cache DIR]

--gpu (desk3b): QEMU virtio-vga-gl with a hidden SDL GL window, the verified Mesa virgl userland (gpu_userland.py files())
staged into the overlay, Chrome with its GPU process: the backend hands PipeWire dma-bufs (virtio-gpu resources, LINEAR)
and Aurora copies the screen into them (CAPTURE FRAME ... buffer=dmabuf); --memfd stages the portal's D-Bus service with
NEXUS_SCREENCAST_DMABUF=0 (the memfd path on the same GPU set-up: the "before"). Both print the CPU per captured frame
(the backend's "end ... system_cpu_ms_per_frame=" line: all CPUs' busy time / frames) into WORK/cpu.json.

--disk: a desktop disk with Chrome/Firefox and media_install.py's screencast group (PipeWire, WirePlumber,
xdg-desktop-portal, dbus-daemon), used read only: this tree's desktop.elf, aurora-app and portal backend (+ its portal
files) and the browser's arguments are staged into a qcow2 overlay (tests/overlay_stage.py). Aurora starts the session
bus, PipeWire and WirePlumber (aurora_mediasession.c). The page tests/fixtures/screencast/getdisplaymedia.html (served
from the host; getDisplayMedia is [SecureContext]: Chrome treats the origin as secure by flag, Firefox by its profile's
dom.securecontext.allowlist) starts sharing on a click; the test answers Aurora's picker with the keyboard (Enter: the first choice; the page
asks for a monitor or a window with displaySurface), then the page classifies every captured frame by the colour its background shows at that
moment (four colours, 700 ms each). A second request is cancelled in the picker (Esc): it must get no frames (Firefox rejects it; Chrome, which picks its
source before asking the portal, ends the track at once).
Checks: the picker lists the choices and shares the chosen one, the track has the screen's (window's) size, >= 60 frames
in 8 s, >= 85 % of the classified frames show the page's current (or previous) colour and all four colours were seen,
Aurora's indicator comes on while sharing and goes after track.stop(), the cancelled request is NotAllowedError, no
kernel or user fault. The overlay is deleted at the end.
"""
from pathlib import Path
import argparse
import http.server
import json
import re
import shutil
import subprocess
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import aurora_vm  # noqa: E402
import nexus_paths  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
PORTAL = ROOT / 'arch/x86_64/portal'
ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('--work', type=Path, default=nexus_paths.runs('screencast'))
ap.add_argument('--disk', type=Path, default=Path(nexus_paths.desk_source()))   # read only
ap.add_argument('--port', type=int, default=9240); ap.add_argument('--qmp-port', type=int, default=4840)
ap.add_argument('--browser', default='chrome', choices=('chrome', 'firefox'))
ap.add_argument('--source', default='screen', choices=('screen', 'window'))
ap.add_argument('--smp', type=int, default=2)
ap.add_argument('--gpu', action='store_true'); ap.add_argument('--memfd', action='store_true')
ap.add_argument('--gpu-cache', type=Path, default=nexus_paths.cache('gpu'))
args = ap.parse_args()
WORK = (args.work / (args.browser + '_' + args.source + ('_gpu' if args.gpu else '') + ('_memfd' if args.memfd else ''))).resolve(); WORK.mkdir(parents=True, exist_ok=True)
for old in WORK.iterdir():
    if old.is_file() and old.suffix in ('.log', '.qcow2', '.png', '.ppm', '.json'): old.unlink()
assert 'new folder' not in str(args.disk).lower(), 'never boot the real desktop disk'
PAGE = (ROOT / 'tests/fixtures/screencast/getdisplaymedia.html').read_bytes()
url = f'http://10.0.2.2:{args.port}/share?{args.source}'
chrome_args = '\n'.join([
    '/home/nexus/Applications/chrome/opt/google/chrome/chrome', '--ozone-platform=wayland', '--disable-gpu-watchdog' if args.gpu else '--disable-gpu', '--no-first-run',
    '--ipc-connection-timeout=120', '--user-data-dir=/tmp/nx-screencast-profile', '--start-maximized',
    '--enable-features=WebRTCPipeWireCapturer', '--use-fake-ui-for-media-stream',   # Chrome's own source dialog: the portal chooses
    f'--unsafely-treat-insecure-origin-as-secure=http://10.0.2.2:{args.port}',
    *(['--enable-logging=stderr', '--vmodule=*/desktop_capture/*=2'] if args.gpu else []),   # desk3b: webrtc's PipeWire/EGL dma-buf decisions in the log
    url, ''])
firefox_args = '\n'.join(['MOZ_ENABLE_WAYLAND=1', 'MOZ_CRASHREPORTER_DISABLE=1', '/opt/firefox/firefox-bin', '--profile', '/home/nexus/ff-screencast-profile',
                          '--no-remote', url, ''])
firefox_prefs = (ROOT / 'arch/x86_64/apps-config/firefox-user.js').read_text() + ''.join(f'user_pref("{k}", {v});\n' for k, v in (
    ('media.navigator.permission.disabled', 'true'), ('media.devices.insecure.enabled', 'true'), ('media.getusermedia.insecure.enabled', 'true'),
    ('media.webrtc.capture.allow-pipewire', 'true'), ('widget.use-xdg-desktop-portal.file-picker', '0'),
    ('dom.securecontext.allowlist', '"10.0.2.2"')))   # getDisplayMedia is [SecureContext]: http://10.0.2.2 counts as secure (Chrome: --unsafely-treat-insecure-origin-as-secure)
QCODE = {' ': 'spc', '.': 'dot', '/': 'slash', '-': 'minus', ':': 'semicolon'}

state = {'results': [], 'done': None, 'captured': None, 'gets': []}
class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self):
        state['gets'].append(self.path)
        if self.path.split('?')[0] == '/share':
            self.send_response(200); self.send_header('content-type', 'text/html'); self.send_header('content-length', str(len(PAGE))); self.end_headers()
            self.wfile.write(PAGE)
        else: self.send_response(404); self.end_headers()
    def do_POST(self):
        body = self.rfile.read(int(self.headers.get('content-length', 0)))
        try: message = json.loads(body)
        except ValueError: message = {'raw': body.decode('latin1')}
        state['results'].append(message)
        if message.get('kind') == 'captured': state['captured'] = message['data']
        if message.get('kind') == 'done': state['done'] = message['data']
        self.send_response(204); self.end_headers()
server = http.server.ThreadingHTTPServer(('127.0.0.1', args.port), Handler)
threading.Thread(target=server.serve_forever, daemon=True).start()

checks = []
def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:600]), flush=True)

overlay = WORK / 'overlay.qcow2'; serial = WORK / 'serial.log'
text = lambda: serial.read_bytes().decode('latin1') if serial.exists() else ''
process = None
try:
    files = {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'nexus/desktop.args': '--aurora\n',
             'usr/libexec/xdg-desktop-portal-aurora': OUT / 'nexus_portal.elf',
             'usr/share/xdg-desktop-portal/portals/aurora.portal': (PORTAL / 'aurora.portal').read_bytes().replace(b'\r\n', b'\n'),
             'usr/share/xdg-desktop-portal/nexusos-portals.conf': (PORTAL / 'nexusos-portals.conf').read_bytes().replace(b'\r\n', b'\n'),
             'usr/share/dbus-1/services/org.freedesktop.impl.portal.desktop.aurora.service': (PORTAL / 'org.freedesktop.impl.portal.desktop.aurora.service').read_bytes().replace(b'\r\n', b'\n'),
             'nexus/chrome-desktop.args': chrome_args}
    if args.browser == 'firefox': files.update({'nexus/apps/firefox.args': firefox_args, 'home/nexus/ff-screencast-profile/user.js': firefox_prefs})
    if args.gpu:   # desk3b: Mesa virgl (EGL/GLES/GBM) for Chrome's GPU process and its PipeWire dma-buf import
        files.update({name: source for name, source in aurora_vm.module('screencast_gpu', ROOT / 'arch/x86_64/gpu_userland.py').files(args.gpu_cache).items()})
    if args.memfd:
        service = (PORTAL / 'org.freedesktop.impl.portal.desktop.aurora.service').read_bytes().replace(b'\r\n', b'\n')
        files['usr/share/dbus-1/services/org.freedesktop.impl.portal.desktop.aurora.service'] = service.replace(
            b'Exec=/usr/libexec/xdg-desktop-portal-aurora', b'Exec=/usr/bin/env NEXUS_SCREENCAST_DMABUF=0 /usr/libexec/xdg-desktop-portal-aurora')
    overlay_stage.stage(args.disk, overlay, files)   # the desktop disk itself is never written
    if args.gpu:
        for stale in args.gpu_cache.glob('ws_gpu_stage_*'): shutil.rmtree(stale, ignore_errors=True)   # gpu_userland.files()' staging copies
    accel = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', aurora_vm.CPU] if aurora_vm.whpx_usable() else ['-accel', 'tcg', '-cpu', 'max']
    command = [aurora_vm.QEMU, *accel, '-smp', str(args.smp), '-m', '2048',
               '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on',
               '-drive', f'file={overlay},format=qcow2,if=ide', '-boot', 'a', '-vga', 'none', '-device', 'virtio-vga-gl' if args.gpu else 'virtio-vga',
               '-display', 'sdl,gl=on' if args.gpu else 'none', '-netdev', 'user,id=network', '-device', 'rtl8139,netdev=network',
               '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', '-serial', f'file:{serial}',
               '-qmp', f'tcp:127.0.0.1:{args.qmp_port},server=on,wait=off', '-no-reboot']
    (WORK / 'cmd.json').write_text(json.dumps(command, indent=1))
    build = aurora_vm.module('screencast_build', ROOT / 'arch/x86_64/build.py')
    process = subprocess.Popen(command, stdout=(WORK / 'qemu.log').open('wb'), stderr=subprocess.STDOUT, startupinfo=build.hidden_startup() if args.gpu else None)
    print('VM', process.pid, flush=True)
    try: build.unthrottle(process.pid)
    except Exception: pass
    q = aurora_vm.Qmp(args.qmp_port)
    def wait(pattern, seconds, after=0):
        end = time.time() + seconds
        while time.time() < end:
            m = re.search(pattern, text()[after:])
            if m: return m
            assert process.poll() is None, 'VM exited'
            assert 'KERNEL_FAULT' not in text(), text()[-3000:]
            time.sleep(.25)
        raise TimeoutError(pattern)
    pos = [960, 540]
    def move_to(x, y):
        while pos != [x, y]:
            dx = max(-90, min(90, x - pos[0])); dy = max(-90, min(90, y - pos[1])); events = []
            if dx: events.append({'type': 'rel', 'data': {'axis': 'x', 'value': dx}})
            if dy: events.append({'type': 'rel', 'data': {'axis': 'y', 'value': dy}})
            pos[0] += dx; pos[1] += dy; q.cmd('input-send-event', {'events': events}); time.sleep(.03)
    def click():
        for down in (True, False): q.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': down}}]}); time.sleep(.15)
    def key(name, down): q.cmd('input-send-event', {'events': [{'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': name}}}]})
    def tap(*names):
        for name in names: key(name, True)
        for name in reversed(names): key(name, False)
        time.sleep(.08)
    wait(r'AURORA READY persistent desktop', 300)
    ready = wait(r'AURORA MEDIA SESSION ready bus=(\d) pipewire=(\d)', 120)
    check('Aurora started the session bus, PipeWire and WirePlumber', ready.group(1) == '1' and ready.group(2) == '1' and 'MEDIA SESSION wireplumber pid=' in text(), ready.group(0))
    time.sleep(3)
    before = len(text())
    if args.browser == 'chrome':
        move_to(864, 1040); click(); wait(r'AURORA WINDOW app=google-chrome', 240, before)
    else:
        tap('ctrl', 'spc'); time.sleep(1.5)
        for ch in 'firefox': tap(QCODE.get(ch, ch)); time.sleep(.03)
        time.sleep(1); tap('ret'); wait(r'AURORA WINDOW app=\S*firefox', 600, before)
    end = time.time() + 240
    while 'GET' not in str(state['gets']) and not any(g.startswith('/share') for g in state['gets']) and time.time() < end: time.sleep(.5)
    time.sleep(8)   # the page renders
    for attempt in range(3):   # a click in the page starts sharing (user activation)
        mark = len(text())
        move_to(960, 560); click()
        try: picker = wait(r'AURORA SHARE PICKER items=(\d+) screens=(\d+)', 60, mark); break
        except TimeoutError: picker = None
    check('the request reaches Aurora\'s picker with the choices', picker and int(picker.group(1)) >= 1 and int(picker.group(2)) == (1 if args.source == 'screen' else 0),
          picker.group(0) if picker else (state['results'][-3:], re.findall(r'AURORA (?:SCREENCAST|PORTAL)[^\n]*', text())[-12:]))   # the page's own error, if any
    def shot(label):
        try:
            from PIL import Image
            ppm = WORK / (label + '.ppm'); q.cmd('screendump', {'filename': str(ppm)})
            with Image.open(ppm) as image: image.convert('RGB').save(WORK / (label + '.png'))
            ppm.unlink()
        except Exception as error: print('screendump failed', error)
    if not picker: shot('no-picker'); raise TimeoutError('no picker')
    time.sleep(1.5)
    mark = len(text()); tap('tab'); time.sleep(.3); tap('ret')   # from Cancel to Share
    chosen = wait(r'AURORA SHARE PICKER (SHARE|CANCEL) ?([^\n]*)', 30, mark)
    check('the user\'s choice is shared (%s)' % args.source, chosen.group(1) == 'SHARE' and chosen.group(2).startswith('output ' if args.source == 'screen' else 'window '), chosen.group(0))
    end = time.time() + 120
    while state['captured'] is None and state['done'] is None and time.time() < end:
        assert process.poll() is None, 'VM exited'
        time.sleep(.5)
    cap = state['captured']
    check('the page captured frames', cap is not None, state['done'] or re.findall(r'AURORA (?:SCREENCAST|PORTAL)[^\n]*', text())[-15:])
    if cap:
        samples = cap['samples']; classified = [s for s in samples if s['seen'] >= 0]
        good = [s for s in classified if s['seen'] in (s['shown'], (s['shown'] - 1) % 4)]
        seen = sorted({s['seen'] for s in classified})
        size = (samples[-1]['w'], samples[-1]['h']) if samples else (0, 0)   # the frames' own size (Chrome's settings may report the source's maximum)
        print('INFO track', cap['label'], cap['settings'], 'frames', cap['frames'], 'classified', len(classified), 'matching', len(good), 'colours', seen, flush=True)
        if args.source == 'screen': check('the track has the screen\'s size (1920x1080)', size == (1920, 1080), size)
        else:
            win = re.findall(r'AURORA CAPTURE SESSION window (\S+)', text()); m = re.findall(r'AURORA CAPTURE FRAME window \S+ (\d+)x(\d+)', text())
            check('the track has the window\'s size', m and size == (int(m[-1][0]), int(m[-1][1])) and size != (1920, 1080), (size, m[-1:] if m else None, win))
        check('>= 60 frames in 8 s (%d)' % cap['frames'], cap['frames'] >= 60, cap['frames'])
        check('>= 85%% of classified frames show the live page colour (%d/%d)' % (len(good), len(classified)), classified and len(good) >= 0.85 * len(classified) and len(classified) >= 0.5 * len(samples), samples[:8])
        check('every page colour was seen in the stream', seen == [0, 1, 2, 3], seen)
        log = text()
        on = log.find('AURORA SCREEN SHARING on'); off = log.find('AURORA SCREEN SHARING off', max(on, 0))
        check('the menu-bar indicator came on while sharing and went after track.stop()', on >= 0 and off > on, (on, off))
    # a second request, cancelled in the picker: Enter without moving to Share
    if cap:
        time.sleep(2); mark = len(text()); move_to(960, 600); click()
        try:
            wait(r'AURORA SHARE PICKER items=', 60, mark); time.sleep(1.5); tap('ret')
            wait(r'AURORA SHARE PICKER CANCEL', 30, mark)
        except TimeoutError as error: print('cancel step:', error)
        end = time.time() + 60
        while state['done'] is None and time.time() < end: time.sleep(.5)
        done = state['done'] or {}
        # Chrome resolves before the portal answers and ends the track when Start says 1; its <video> may count one
        # placeholder frame meanwhile - no screen content: the backend published no stream (Start -> 1, 0 streams)
        no_stream = re.search(r'AURORA SCREENCAST Start \S+ -> 1 \(0 streams\)', text()[mark:])
        refused = (done.get('cancelled') and done.get('name') == 'NotAllowedError') or (done.get('resolved') and done.get('ended') and (done.get('frames2') or 0) <= 1 and no_stream)
        check('a request cancelled in the picker gets no frames (rejected, or its track ends at once with no stream)', refused, ({k: v for k, v in done.items() if k != 'result'}, bool(no_stream)))
    if args.gpu:   # desk3b: the buffer type both sides used, and what a frame cost
        time.sleep(3); log = text()
        stream = re.findall(r'AURORA SCREENCAST stream \S+: BGR\w+ \d+x\d+ up to \d+/\d+ frames/s buffers=(\w+)', log)
        aurora = re.findall(r'AURORA CAPTURE FRAME (?:output|window) \S+ \d+x\d+ frames=\d+ buffer=(\w+)', log)
        end = re.findall(r'AURORA SCREENCAST stream \S+: end frames=(\d+) fps=([\d.]+) buffers=(\w+) system_cpu_ms_per_frame=([\d.]+) backend_cpu_ms_per_frame=([\d.]+)', log)
        want = 'memfd' if args.memfd else 'dmabuf'
        check('GPU: the stream negotiated %s buffers and Aurora copied into %s' % (want, 'shm' if args.memfd else 'dma-bufs'),
              stream and stream[0] == want and aurora and aurora[0] == ('shm' if args.memfd else 'dmabuf'), (stream, aurora[:3]))
        if end:
            frames, fps, kind, system, backend = end[0]
            cpu = {'mode': want, 'frames': int(frames), 'fps': float(fps), 'system_cpu_ms_per_frame': float(system), 'backend_cpu_ms_per_frame': float(backend), 'smp': args.smp}
            (WORK / 'cpu.json').write_text(json.dumps(cpu, indent=1)); print('INFO cpu per captured frame', cpu, flush=True)
        check('GPU: the stream-end line reports the CPU per captured frame', end, end)
    shot('final')
except TimeoutError as error:
    check('the test ran to the end', False, error)
finally:
    if process:
        try: q.cmd('quit')
        except Exception: pass
        try: process.wait(30)
        except subprocess.TimeoutExpired: process.kill(); process.wait()
    server.shutdown()
    overlay.unlink(missing_ok=True)
log = text()
(WORK / 'results.json').write_text(json.dumps(state['results'], indent=1))
for line in log.splitlines():
    if 'SCREENCAST' in line or 'SHARE PICKER' in line or 'CAPTURE SESSION' in line or 'MEDIA SESSION' in line: print(line)
check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
