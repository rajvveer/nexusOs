"""Shared code of the Windows-games graphics tests (tests/test_wine_gfx*.py): the Windows test programs
(tests/wine/wg*.c, built with the pinned zig for x86_64 and x86), the VM in the launcher's two display modes, the guest
runner script, and pixel checks on screendumps.

Launcher modes (arch/x86_64/build.py desktop):
  default   -device virtio-vga, no host OpenGL: Mesa renders on the CPU (llvmpipe / lavapipe)
  gpu       -device virtio-vga-gl -display sdl,gl=on (build.py --gpu): OpenGL through virgl on the host GPU; the QEMU
            window stays hidden (STARTUPINFO SW_HIDE), as in tests/test_x64_gpu.py
The machine is the launcher's: q35, NVMe root (a qcow2 overlay over the given disk, so the disk is never written),
e1000e, xHCI keyboard + tablet (absolute pointer: move_to() is exact).

Host etiquette: when the setting NEXUS_QUIET_HOST names a file and that file exists, no VM is started unless its first
line is "owner=<NEXUS_QUIET_OWNER>" (the boot waits, checking once a minute; see quiet_host_wait).
"""
from pathlib import Path
import hashlib
import http.server
import io
import json
import os
import re
import socketserver
import subprocess
import sys
import tarfile
import threading
import time
import urllib.request

sys.path.insert(0, str(Path(__file__).resolve().parent))
import nexus_paths  # noqa: E402
import aurora_vm  # noqa: E402
import overlay_stage  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
OUT = aurora_vm.OUT
ZIG = ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'
WINE = '/usr/bin/wine'
WINEGFX = '/usr/bin/winegfx'   # the Direct3D renderer switch (arch/x86_64/gamegfx_install.py)
ALLOW_SHOTS = {'home/nexus/.aurora/screen-capture.conf': '# System Settings > Privacy > Screen recording\nallow=/usr/bin/nexus-gfx-tool\n'}   # the guest tool takes its pictures without asking
# name -> (sources, libraries, extra compiler arguments). Direct3D and Vulkan are loaded at run time (LoadLibrary), so a
# missing DLL is a reported failure, not a program that does not start.
PROGRAMS = {
    'wggl': (['wggl.c'], ['-lopengl32', '-lgdi32', '-luser32'], []),
    'wgd3d9': (['wgd3d9.c'], ['-lgdi32', '-luser32'], []),
    'wgd3d11': (['wgd3d11.c'], ['-lgdi32', '-luser32'], []),
    'wgd3d8': (['wgd3d8.c'], ['-lgdi32', '-luser32'], []),
    'wgddraw': (['wgddraw.c'], ['-lgdi32', '-luser32'], []),
    'wgd3d12': (['wgd3d12.c'], ['-lgdi32', '-luser32'], []),
    'wgmode': (['wgmode.c'], ['-lopengl32', '-lgdi32', '-luser32'], []),
    'wgvk': (['wgvk.c'], ['-lgdi32', '-luser32'], ['@vulkan']),   # @vulkan: -I the pinned Khronos headers (vulkan_include)
}
ARCHES = (('x86_64', 64), ('x86', 32))
LOCK = ROOT / 'tests/wine/gfx-lock.json'


def vulkan_include(cache=None):
    """Include folder with Khronos' Vulkan C headers: extracted once from the pinned Debian libvulkan-dev package
    (tests/wine/gfx-lock.json: URL, size, SHA-256) into the cache NEXUS_WINE_GFX_CACHE (nexus_paths.cache('wine-gfx'))."""
    pin = json.loads(LOCK.read_text())['vulkan-headers']; cache = Path(cache) if cache else nexus_paths.cache('wine-gfx')
    include = cache / ('vulkan-headers-' + pin['version']) / 'include'
    if (include / 'vulkan/vulkan_core.h').is_file() and (include / '.sha256').is_file() and (include / '.sha256').read_text().strip() == pin['sha256']: return include
    cache.mkdir(parents=True, exist_ok=True); deb = cache / pin['url'].rsplit('/', 1)[1]
    if not (deb.is_file() and deb.stat().st_size == pin['bytes'] and hashlib.sha256(deb.read_bytes()).hexdigest() == pin['sha256']):
        if not pin['url'].startswith('https://deb.debian.org/'): raise SystemExit('unexpected origin in gfx-lock.json: ' + pin['url'])
        with urllib.request.urlopen(pin['url'], timeout=120) as response: data = response.read(pin['bytes'] + 1)
        if len(data) != pin['bytes'] or hashlib.sha256(data).hexdigest() != pin['sha256']: raise SystemExit('verification failed for ' + pin['url'])
        deb.write_bytes(data)
    data = deb.read_bytes(); offset = 8; payload = None
    if data[:8] != b'!<arch>\n': raise SystemExit('not a Debian package: %s' % deb)
    while offset + 60 <= len(data):
        header = data[offset:offset + 60]; size = int(header[48:58])
        if header[:16].decode().strip().rstrip('/').startswith('data.tar'): payload = data[offset + 60:offset + 60 + size]
        offset += 60 + size + (size & 1)
    if payload is None: raise SystemExit('no data.tar in %s' % deb)
    with tarfile.open(fileobj=io.BytesIO(payload)) as archive:
        for member in archive:
            name = member.name[2:] if member.name.startswith('./') else member.name
            if not member.isfile() or '..' in name.split('/') or not name.endswith('.h') or not name.startswith(tuple(pin['paths'])): continue
            target = include.joinpath(*name[len('usr/include/'):].split('/')); target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(archive.extractfile(member).read())
    (include / '.sha256').write_text(pin['sha256'] + '\n')
    return include


def build_programs(out, names=None, quiet=False):
    """{'wggl64.exe': Path, ...}: every program for both architectures (-Wall -Wextra -Werror)."""
    out = Path(out); out.mkdir(parents=True, exist_ok=True); built = {}
    env = dict(os.environ); cache = nexus_paths.cache('wine-gfx') / 'zig-cache'   # shared by every run
    env.setdefault('ZIG_LOCAL_CACHE_DIR', str(cache / 'local')); env.setdefault('ZIG_GLOBAL_CACHE_DIR', str(cache / 'global'))
    for name, (sources, libraries, extra) in PROGRAMS.items():
        if names and name not in names: continue
        for arch, bits in ARCHES:
            exe = out / ('%s%d.exe' % (name, bits))
            extra = [a for e in extra for a in (['-I', str(vulkan_include())] if e == '@vulkan' else [e])]
            command = [str(ZIG), 'cc', '-target', arch + '-windows-gnu', '-O2', '-Wall', '-Wextra', '-Werror', *extra,
                       *[str(ROOT / 'tests/wine' / s) for s in sources], *libraries, '-o', str(exe)]
            r = subprocess.run(command, capture_output=True, text=True, env=env)
            if r.returncode: raise SystemExit('building %s failed:\n%s' % (exe.name, (r.stdout + r.stderr)[-4000:]))
            exe.with_suffix('.pdb').unlink(missing_ok=True); built[exe.name] = exe
            if not quiet: print('built', exe.name, exe.stat().st_size, flush=True)
    return built


def quiet_host_wait(log=print, poll=60, limit=6 * 3600):
    """Wait while the host asks for quiet (NEXUS_QUIET_HOST file present and not owned by NEXUS_QUIET_OWNER)."""
    name = nexus_paths.setting('NEXUS_QUIET_HOST'); owner = nexus_paths.setting('NEXUS_QUIET_OWNER', '')
    if not name: return 0.0
    path = Path(name); started = time.time(); told = False
    while path.exists():
        try: first = path.read_text(errors='replace').splitlines()[0].strip()
        except (OSError, IndexError): first = ''
        if owner and first == 'owner=' + owner: break
        if not told: log('quiet host: waiting for %s to go away' % path); told = True
        if time.time() - started > limit: raise SystemExit('quiet host: %s still present after %d s' % (path, limit))
        time.sleep(poll)
    return time.time() - started


def build_guest_tool(out):
    """out/nexus-gfx-tool.elf from arch/x86_64/gamegfx_user.c (screenshots through Aurora's control socket)."""
    out = Path(out); out.mkdir(parents=True, exist_ok=True); target = out / 'nexus-gfx-tool.elf'
    env = dict(os.environ); cache = nexus_paths.cache('wine-gfx') / 'zig-cache'   # shared by every run
    env.setdefault('ZIG_LOCAL_CACHE_DIR', str(cache / 'local')); env.setdefault('ZIG_GLOBAL_CACHE_DIR', str(cache / 'global'))
    r = subprocess.run([str(ZIG), 'cc', '-target', 'x86_64-linux-gnu.2.36', '-O2', '-fPIE', '-pie', '-Wall', '-Wextra', '-Werror',
                        str(ROOT / 'arch/x86_64/gamegfx_user.c'), '-o', str(target)], capture_output=True, text=True, env=env)
    if r.returncode: raise SystemExit('building nexus-gfx-tool failed:\n' + (r.stdout + r.stderr)[-3000:])
    return target


class Host:
    """The host side the guest reaches at 10.0.2.2:PORT (QEMU user network).
       GET /gate/NAME     200 once open_gate(NAME) was called (the runner's "gate" command), else 404
       GET /shot          200 + a file name while a screenshot is wanted (nexus-gfx-tool serve), 404 otherwise, 410 at the end
       POST /upload/NAME  stored in upload_dir"""
    def __init__(self, port, upload_dir):
        self.gates = set(); self.uploads = Path(upload_dir); self.uploads.mkdir(parents=True, exist_ok=True)
        self.wanted = None; self.finished = False; self.arrived = threading.Event(); self.polls = 0
        owner = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args): pass

            def reply(self, code, body=b''):
                self.send_response(code); self.send_header('Content-Length', str(len(body))); self.end_headers(); self.wfile.write(body)

            def do_GET(self):
                if self.path.startswith('/gate/'): self.reply(200 if self.path[6:] in owner.gates else 404, b'gate')
                elif self.path == '/shot':
                    owner.polls += 1; name = owner.wanted
                    self.reply(410 if owner.finished else 200 if name else 404, (name or '').encode())
                else: self.reply(404)

            def do_POST(self):
                size = int(self.headers.get('Content-Length', '0')); data = self.rfile.read(size)
                name = self.path[8:] if self.path.startswith('/upload/') else ''
                if not name or '/' in name or chr(92) in name or '..' in name: self.reply(404); return
                (owner.uploads / name).write_bytes(data); self.reply(200)
                if name == owner.wanted: owner.wanted = None; owner.arrived.set()

        class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
            daemon_threads = True; allow_reuse_address = True

        self.http = Server(('127.0.0.1', port), Handler)
        threading.Thread(target=self.http.serve_forever, daemon=True).start()

    def open_gate(self, name): self.gates.add(name)

    def guest_shot(self, name, seconds=30):
        """The compositor's picture of the primary display (nexus-gfx-tool serve in the guest) as an RGB image."""
        from PIL import Image
        file = name + '.nxframe'; self.arrived.clear(); self.wanted = file
        if not self.arrived.wait(seconds): self.wanted = None; raise TimeoutError('no screenshot from the guest (polls=%d)' % self.polls)
        data = (self.uploads / file).read_bytes(); (self.uploads / file).unlink()
        line, _, pixels = data.partition(b'\n'); words = line.split()
        if len(words) != 7 or words[:2] != [b'NXFRAME', b'1']: raise ValueError('guest screenshot failed: %r' % data[:80])
        width, height, stride = int(words[2]), int(words[3]), int(words[4])
        if len(pixels) < stride * height: raise ValueError('short guest screenshot: %d of %d bytes' % (len(pixels), stride * height))
        return Image.frombuffer('RGB', (width, height), pixels, 'raw', 'BGRX', stride, 1).copy()

    def finish(self): self.finished = True

    def close(self):
        self.http.shutdown(); self.http.server_close()


# ------------------------------------------------------------------ guest script (nexus-wine-runner syntax)
def q(argument):
    text = str(argument).replace('\\', '\\\\').replace('"', '\\"')
    return '"%s"' % text if not text or any(ch in text for ch in ' \t\'#') else text


def z(path):
    """The Windows path of a Unix path (Wine's Z: drive)."""
    return 'Z:' + path.replace('/', '\\')


class Script:
    def __init__(self, http_port, env=()):
        self.lines = []
        for name, value in (('HOME', '/home/nexus'), ('USER', 'nexus'), ('LOGNAME', 'nexus'), ('PATH', '/usr/bin:/bin'), ('LANG', 'C.UTF-8'),
                            ('WINEDEBUG', 'err+all,fixme-all'), *env):
            self.cmd('env', '%s=%s' % (name, value))
        self.cmd('host', str(http_port)); self.cmd('cd', '/home/nexus')
        self.bg('shotd', '/usr/bin/nexus-gfx-tool', 'serve', str(http_port))   # screenshots the host asks for (Host.guest_shot)

    def cmd(self, name, *words): self.lines.append(' '.join([name, *map(q, words)]))
    def run(self, tag, seconds, *argv): self.cmd('run', tag, str(seconds), *argv)
    def bg(self, tag, *argv): self.cmd('bg', tag, *argv)
    def text(self): return '\n'.join(self.lines) + '\n'

    def prefix(self):
        """Create (or update) the Wine prefix and switch the crash dialog off."""
        self.cmd('mark', 'PHASE prefix')
        self.run('boot', 1800, '/usr/bin/wineboot', '--init')
        self.run('nocrashdlg', 300, WINE, 'reg', 'add', r'HKCU\Software\Wine\WineDbg', '/v', 'ShowCrashDialog', '/t', 'REG_DWORD', '/d', '0', '/f')

    def finish(self):
        """Wait for every Windows process to end, flush the disk, end the screenshot helper (gate "finish": Host.finish)."""
        self.cmd('mark', 'PHASE cleanup')
        self.cmd('procwait', '.exe', '120'); self.cmd('procwait', 'wineserver', '60'); self.cmd('sync')
        self.cmd('gate', 'finish', '60'); self.cmd('wait', 'shotd', '30')

    def staged(self, tag, stages, seconds, *argv):
        """A program that shows `stages` one after the other: it holds each (READY stage=S) until the host has looked
        at the screen (gate TAG-S) and the runner wrote the stage's quit file."""
        quit_file = '/tmp/wgq-' + tag
        self.bg(tag, *argv, '--hold', str(seconds), '--quit-file', z(quit_file))
        for stage in stages:
            self.cmd('gate', '%s-%s' % (tag, stage), str(seconds)); self.cmd('write', '%s.%s' % (quit_file, stage), 'go')
        self.cmd('wait', tag, str(seconds))
        for stage in stages: self.cmd('rm', '%s.%s' % (quit_file, stage))


# ------------------------------------------------------------------ VM
class GfxVm(aurora_vm.Vm):
    """The launcher's machine in one of its display modes; QMP input goes to the USB tablet (absolute) and keyboard."""
    KEYS = {' ': 'spc', '\n': 'ret', '-': 'minus', '.': 'dot', '/': 'slash', '=': 'equal', ';': 'semicolon', "'": 'apostrophe',
            ',': 'comma', '\\': 'backslash', '\t': 'tab'}
    SHIFTED = {':': 'semicolon', '_': 'minus', '>': 'dot', '"': 'apostrophe', '|': 'backslash', '!': '1', '&': '7', '%': '5', '*': '8',
               '(': '9', ')': '0', '?': 'slash', '<': 'comma', '+': 'equal'}

    def __init__(self, work, disk, qmp_port, files=None, mode='default', accel='auto', smp=4, memory='3072', width=1920, height=1080, extra=(), host=None):
        """files: {guest path: host Path or bytes} staged into the overlay (tests/overlay_stage.py), not into disk."""
        self.work = Path(work); self.work.mkdir(parents=True, exist_ok=True)
        self.serial, self.overlay = self.work / 'serial.log', self.work / 'overlay.qcow2'
        for old in self.work.iterdir():
            if old.is_file() and old.suffix in ('.log', '.qcow2', '.png', '.ppm'): old.unlink()
        nexus_paths.refuse_user_disk(disk, 'test disk')
        if files: overlay_stage.stage(disk, self.overlay, files)
        else: subprocess.run([aurora_vm.QEMU_IMG, 'create', '-q', '-f', 'qcow2', '-b', str(Path(disk).resolve()), '-F', 'raw', str(self.overlay)], check=True)
        self.quiet_seconds = quiet_host_wait()
        self.accel = ('whpx' if aurora_vm.whpx_usable() else 'tcg') if accel == 'auto' else accel
        self.mode = mode; self.width, self.height = width, height
        acceleration = ['-accel', 'tcg', '-cpu', 'max'] if self.accel == 'tcg' else ['-accel', 'whpx,kernel-irqchip=' + (aurora_vm.venus_irqchip() if mode == 'venus' else 'off'), '-cpu', aurora_vm.CPU]
        gl = mode in ('gpu', 'venus'); qemu = aurora_vm.QEMU; environment = None
        venus_device = None
        if mode == 'venus':   # Vulkan on the host GPU (aurora_vm.venus_launch)
            qemu, environment, venus_device = aurora_vm.venus_launch()
            if os.environ.get('NEXUS_QEMU_VENUS_CPU'): acceleration = [*acceleration[:-1], os.environ['NEXUS_QEMU_VENUS_CPU']]
            if os.environ.get('NEXUS_QEMU_VENUS_EXTRA'): extra = (*extra, *os.environ['NEXUS_QEMU_VENUS_EXTRA'].split())   # more QEMU arguments (debugging: a second monitor)
        device = venus_device or ('virtio-vga-gl' if mode == 'gpu' else 'virtio-vga')
        video = ['-vga', 'none', '-device', device + ',id=video0', '-display', 'sdl,gl=on' if gl else 'none']
        command = [qemu, *acceleration, '-smp', str(smp), '-m', memory, '-machine', 'q35',
                   '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on', '-boot', 'a',
                   '-drive', f'if=none,id=root,file={self.overlay},format=qcow2', '-device', 'nvme,serial=nexus-root,drive=root', *video,
                   '-netdev', 'user,id=network', '-device', 'e1000e,netdev=network',
                   '-device', 'qemu-xhci,id=xhci', '-device', 'usb-kbd,bus=xhci.0,display=video0', '-device', 'usb-tablet,bus=xhci.0,display=video0',
                   '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', '-serial', f'file:{self.serial}',
                   '-qmp', f'tcp:127.0.0.1:{qmp_port},server=on,wait=off', '-no-reboot', *extra]
        (self.work / 'cmd.json').write_text(json.dumps(command, indent=1))
        startup = None
        if gl and hasattr(subprocess, 'STARTUPINFO'):   # the SDL window stays hidden (SW_HIDE applies to the first ShowWindow)
            startup = subprocess.STARTUPINFO(); startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW; startup.wShowWindow = 0
        self.proc = subprocess.Popen(command, stdout=(self.work / 'qemu.log').open('wb'), stderr=subprocess.STDOUT, startupinfo=startup, env=environment)
        print('VM', self.proc.pid, self.accel, mode, 'smp', smp, 'memory', memory, flush=True)
        try: nexus_paths.unthrottle(self.proc.pid)
        except Exception: pass
        self.q = aurora_vm.Qmp(qmp_port); self.pos = [width // 2, height // 2]; self.host = host

    def type(self, text):
        for ch in text:
            if ch in self.SHIFTED: self.key('shift', True); self.tap(self.SHIFTED[ch]); self.key('shift', False)
            elif ch.isupper(): self.key('shift', True); self.tap(ch.lower()); self.key('shift', False)
            else: self.tap(self.KEYS.get(ch, ch))

    def move_to(self, x, y):
        """Absolute pointer position in screen pixels (Aurora maps the tablet's 0..32767 to the first display)."""
        x = max(0, min(self.width - 1, int(x))); y = max(0, min(self.height - 1, int(y)))
        ax = (x * 32767 + self.width - 2) // (self.width - 1); ay = (y * 32767 + self.height - 2) // (self.height - 1)
        # The tablet is bound to the display (usb-tablet,display=video0): the event names that console, or QEMU finds no
        # handler. It reports only axes that changed: a nudge first makes the guest see both axes of the target.
        for vx, vy in ((ax + 64 if ax < 32000 else ax - 64, ay + 64 if ay < 32000 else ay - 64), (ax, ay)):
            self.q.cmd('input-send-event', {'device': 'video0', 'head': 0, 'events': [{'type': 'abs', 'data': {'axis': 'x', 'value': vx}},
                                                                                     {'type': 'abs', 'data': {'axis': 'y', 'value': vy}}]})
            time.sleep(.05)
        self.pos = [x, y]

    def move(self, dx, dy, step=40, delay=.03):
        self.move_to(self.pos[0] + dx, self.pos[1] + dy)

    def button(self, name, down):
        self.q.cmd('input-send-event', {'device': 'video0', 'head': 0, 'events': [{'type': 'btn', 'data': {'button': name, 'down': down}}]}); time.sleep(.12)

    def park(self):
        """Take the pointer out of every window's way (bottom-right corner) before a screendump."""
        self.move_to(self.width - 2, self.height - 2); time.sleep(.2)

    def alt(self, key): self.key('alt', True); self.tap(key); self.key('alt', False)
    def ctrl(self, key): self.key('ctrl', True); self.tap(key); self.key('ctrl', False)

    def shot(self, label, guest=None):
        """The screen as an RGB image (and WORK/<label>.png). default mode: QMP screendump (what QEMU displays).
        gpu mode: the scanout is an OpenGL texture QEMU cannot dump ("no surface"), so the compositor's presented
        picture is fetched from the guest (self.host: a Host whose nexus-gfx-tool daemon runs in the guest)."""
        if guest is None: guest = self.mode in ('gpu', 'venus')
        if not guest: return super().shot(label)
        picture = self.host.guest_shot(label); picture.save(self.work / (label + '.png')); return picture


class Conductor:
    """Follows the guest's serial log: wait for lines after a mark, find windows, take screendumps."""
    def __init__(self, vm): self.vm = vm; self.mark = 0

    def log(self): return self.vm.text()
    def here(self): self.mark = len(self.log()); return self.mark

    def wait(self, pattern, seconds=60, after=None):
        start = self.mark if after is None else after; end = time.time() + seconds
        while True:
            m = re.search(pattern, self.log()[start:])
            if m or time.time() > end or self.vm.proc.poll() is not None: return m
            time.sleep(0.2)

    def all(self, pattern, after=None): return re.findall(pattern, self.log()[self.mark if after is None else after:])

    def window(self, title, seconds=120, after=None):
        """(app, title, x, y) of a toplevel whose title (when mapped or changed later) matches the regex `title`."""
        m = self.wait(r'AURORA (?:WINDOW|TITLE) app=(\S*) title=(%s) x=(-?\d+) y=(-?\d+)\r?\n' % title, seconds, after)
        return (m.group(1), m.group(2), int(m.group(3)), int(m.group(4))) if m else None

    def shot(self, name):
        try: return self.vm.shot(name)
        except Exception as error: print('screenshot failed', name, error, flush=True); return None

    def close(self, win, settle=0.8):
        self.vm.move_to(win[2] + 140, win[3] + 12); time.sleep(0.3); self.vm.click(); time.sleep(settle); self.vm.alt('f4')


# ------------------------------------------------------------------ the scene on a screendump (tests/wine/wgcommon.h)
SAMPLES = [   # (x, y as fractions of the client area, (r, g, b), tolerance, name): wg_samples[]
    (0.015, 0.03, (0, 64, 128), 6, 'background'), (0.500, 0.97, (0, 64, 128), 6, 'background-bottom'),
    (0.175, 0.25, (255, 0, 0), 6, 'red'), (0.500, 0.25, (0, 255, 0), 6, 'green'), (0.825, 0.25, (0, 0, 255), 6, 'blue'),
    (0.500, 0.50, (0, 128, 0), 14, 'lit'),
    (0.110, 0.67, (255, 255, 0), 6, 'texel-yellow'), (0.240, 0.67, (255, 0, 255), 6, 'texel-magenta'),
    (0.110, 0.83, (0, 255, 255), 6, 'texel-cyan'), (0.240, 0.83, (255, 255, 255), 6, 'texel-white'),
    (0.500, 0.75, (255, 255, 255), 6, 'depth'), (0.825, 0.75, (128, 128, 128), 10, 'blend'),
]
READY = (r'WG (\S+) READY stage=(\S+) bits=(\d+) hwnd=\S+ client=(-?\d+),(-?\d+) size=(\d+),(\d+) '
         r'window=(-?\d+),(-?\d+),(-?\d+),(-?\d+)')


def scene_on_screen(picture, left, top, width, height):
    """(ok, wrong samples) for the scene whose client area is at left,top with the given size on the screendump."""
    wrong = []
    for fx, fy, colour, tolerance, name in SAMPLES:
        x, y = left + min(width - 1, int(fx * width)), top + min(height - 1, int(fy * height))
        if not (0 <= x < picture.width and 0 <= y < picture.height): wrong.append((name, 'off-screen', (x, y))); continue
        got = picture.getpixel((x, y))
        if any(abs(a - b) > tolerance for a, b in zip(got, colour)): wrong.append((name, got, colour))
    return not wrong, wrong


def find_scene(picture, width, height, hint=None, step=4):
    """Top-left corner of the scene's client area on a screendump: the hint if the scene is there, else a search for
    the red quad's top-left corner (a window the compositor placed somewhere else than reported)."""
    if hint and scene_on_screen(picture, hint[0], hint[1], width, height)[0]: return hint
    rx, ry = int(0.05 * width), int(0.10 * height)   # the red quad starts here inside the client area
    pixels = picture.load()

    def red(x, y): p = pixels[x, y]; return p[0] > 240 and p[1] < 16 and p[2] < 16
    for y in range(0, picture.height, step):
        for x in range(0, picture.width, step):
            if not red(x, y): continue
            while x > 0 and red(x - 1, y): x -= 1
            while y > 0 and red(x, y - 1): y -= 1
            for dx in (0, -1, 1):
                for dy in (0, -1, 1):
                    left, top = x - rx + dx, y - ry + dy
                    if left >= 0 and top >= 0 and scene_on_screen(picture, left, top, width, height)[0]: return (left, top)
            return None
    return None


def counter_on_screen(picture, left, top):
    """The benchmark frame counter (wgcommon.h WG_COUNTER_*) at the client area's top-left corner, or None."""
    cell, bits = 8, 16

    def level(i): r, g, b = picture.getpixel((left + (i + 1) * cell + cell // 2, top + cell // 2)); return (r + g + b) // 3
    if level(-1) < 200 or level(bits) > 60: return None
    value = 0
    for i in range(bits):
        v = level(i)
        if 60 <= v <= 200: return None
        if v > 200: value |= 1 << i
    return value
