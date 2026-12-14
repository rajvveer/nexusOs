"""Shared pieces of the Windows-games io tests (tests/test_wine_io*.py): the VM (the launcher's machine: q35, NVMe root,
xHCI keyboard + tablet (+ relative mouse), AC'97 or HDA into QEMU's wav backend), the guest runner script, the
conductor that follows the serial log, the zig builds of tests/wine/wi*.c and the captured-audio analysis.

The prepared desktop disk given to a test is never written: the test's files go into a qcow2 overlay on top of it
(tests/overlay_stage.py), which also takes the guest's own writes and is deleted afterwards.
Host rule of the games round: no new VM while D:\\nexustest\\wave3\\QUIET_HOST.txt exists (the user is gaming; its first
line "owner=NAME" lets NAME through): quiet_wait() is called before every boot (file: NEXUS_QUIET_FILE, name: NEXUS_AGENT).
"""
from pathlib import Path
import json
import os
import re
import select
import socket
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import aurora_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = aurora_vm.OUT
ZIG = ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'
WINE = '/usr/bin/wine'
ARCHES = {64: 'x86_64', 32: 'x86'}
PROGRAMS = {   # name: (source, extra compiler arguments)
    'wisound': ('wisound.c', ['-lwinmm', '-ldsound', '-lole32']),
    'witime': ('witime.c', ['-lwinmm']),
    'wiinput': ('wiinput.c', ['-municode', '-Wl,--subsystem,windows', '-lgdi32', '-luser32', '-ldinput8', '-lole32']),
    'wipad': ('wipad.c', ['-ldinput8', '-lole32', '-luser32']),
    'wisuspend': ('wisuspend.c', ['-luser32']),
}


def quiet_wait(log=print, limit=6 * 3600):
    """Wait while the host's quiet file exists (unless its first line names this agent)."""
    path = Path(os.environ.get('NEXUS_QUIET_FILE', r'D:\nexustest\wave3\QUIET_HOST.txt')); me = os.environ.get('NEXUS_AGENT', 'io')
    start = time.time(); told = False
    while path.exists():
        try: first = path.read_text(errors='replace').splitlines()[:1]
        except OSError: first = []
        if first and first[0].strip() == 'owner=' + me: return
        if not told: log('QUIET_HOST: %s exists, no VM until it is gone' % path); told = True
        if time.time() - start > limit: raise SystemExit('QUIET_HOST still set after %d s' % limit)
        time.sleep(60)


def build_programs(out, names=None, bits=(64, 32)):
    """zig cc tests/wine/<name>.c for each architecture -> {'<name><bits>.exe': Path}."""
    out = Path(out); out.mkdir(parents=True, exist_ok=True); built = {}
    for name in names or PROGRAMS:
        source, extra = PROGRAMS[name]
        if not (ROOT / 'tests/wine' / source).is_file(): continue
        for b in bits:
            exe = out / ('%s%d.exe' % (name, b))
            subprocess.run([str(ZIG), 'cc', '-target', ARCHES[b] + '-windows-gnu', '-O1', '-g0', '-Wall', '-Wextra', '-Werror',
                            str(ROOT / 'tests/wine' / source), *extra, '-o', str(exe)], check=True)
            exe.with_suffix('.pdb').unlink(missing_ok=True); built[exe.name] = exe
    return built


def build_linux(out, source, name):
    """zig cc arch/x86_64/<source> for x86_64-linux-gnu (a guest helper of a test) -> Path."""
    out = Path(out); out.mkdir(parents=True, exist_ok=True); target = out / name
    subprocess.run([str(ZIG), 'cc', '-target', 'x86_64-linux-gnu.2.41', '-O2', '-fPIE', '-pie', '-Wall', '-Wextra', '-Werror', str(ROOT / 'arch/x86_64' / source), '-o', str(target)], check=True)
    return target


def build_wayland(out, source, name):
    """zig cc arch/x86_64/<source> as a native Wayland client (the desktop build's SDK and libwayland-client) -> Path."""
    out = Path(out); out.mkdir(parents=True, exist_ok=True); target = out / name; sdk = OUT / 'desktop-sdk'
    subprocess.run([str(ZIG), 'cc', '-target', 'x86_64-linux-gnu.2.41', '-O2', '-fPIE', '-pie', '-Wall', '-Wextra', '-Werror', '-I', str(sdk / 'usr/include'), '-I', str(sdk),
                    str(ROOT / 'arch/x86_64' / source), str(sdk / 'xdg-shell-protocol.c'), str(OUT / 'chrome-root/usr/lib/x86_64-linux-gnu/libwayland-client.so.0.23.1'), '-o', str(target)], check=True)
    return target


def nexus_paths_module(): return aurora_vm.module('wine_io_nexus_paths', ROOT / 'arch/x86_64/nexus_paths.py')


def q(argument):
    """Quote one argument for nexus-wine-runner: backslash escapes, double quotes around blanks."""
    text = str(argument).replace('\\', '\\\\').replace('"', '\\"')
    return '"%s"' % text if not text or any(ch in text for ch in ' \t\'#') else text


def z(path): return 'Z:' + path.replace('/', '\\')


class Script:
    """A nexus-wine-runner script (arch/x86_64/wine_runner_user.c)."""
    def __init__(self, http_port, debug='err+all,fixme-all'):
        self.lines = []
        for name, value in (('HOME', '/home/nexus'), ('USER', 'nexus'), ('LOGNAME', 'nexus'), ('PATH', '/usr/bin:/bin'), ('LANG', 'C.UTF-8'), ('WINEDEBUG', debug)):
            self.cmd('env', '%s=%s' % (name, value))
        self.cmd('host', str(http_port)); self.cmd('cd', '/home/nexus')

    def cmd(self, name, *words): self.lines.append(' '.join([name, *map(q, words)]))
    def run(self, tag, seconds, *argv): self.cmd('run', tag, str(seconds), *argv)
    def bg(self, tag, *argv): self.cmd('bg', tag, *argv)
    def wait(self, tag, seconds): self.cmd('wait', tag, str(seconds))
    def gate(self, name, seconds=900): self.cmd('gate', name, str(seconds))
    def mark(self, text): self.cmd('mark', text)
    def prefix(self):
        """Create the Wine prefix (seconds when the disk already has one) and switch the crash dialog off."""
        self.mark('PHASE prefix'); self.run('boot', 1800, '/usr/bin/wineboot', '--init')
        self.run('nocrashdlg', 300, WINE, 'reg', 'add', r'HKCU\Software\Wine\WineDbg', '/v', 'ShowCrashDialog', '/t', 'REG_DWORD', '/d', '0', '/f')
    def finish(self):
        self.mark('PHASE cleanup'); self.cmd('procwait', '.exe', '120'); self.cmd('procwait', 'wineserver', '60'); self.cmd('sync')
    def text(self): return '\n'.join(self.lines) + '\n'


def tree_files(script, disk_build=False):
    """What every io test stages from the worktree: Aurora, aurora-app, the runner with its script, and the tree's
    winewayland.so when it was built (arch/x86_64/winewayland_build.py build). disk_build: only the runner and the
    script - the disk's own Aurora and Wine driver run (a baseline of what a disk has)."""
    files = {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'usr/bin/nexus-wine-runner': OUT / 'wine_runner_user.elf',
             'nexus/wine-test.script': script, 'nexus/desktop.args': '--aurora\n/usr/bin/nexus-wine-runner\n/nexus/wine-test.script\n'}
    if disk_build: del files['sbin/init'], files['bin/aurora-app']
    elif (OUT / 'winewayland.so').is_file() and (OUT / 'winewayland-work').is_dir(): files['usr/lib/x86_64-linux-gnu/wine/x86_64-unix/winewayland.so'] = OUT / 'winewayland.so'
    return files


class TcpChannel:
    """A QMP channel on a TCP port for launcher_input.PointerSwitch - tests only (ports of the agent's range): the
    launcher's own channel is a named pipe (launcher_input.PipeChannel). Unlike QEMU's pipe a TCP monitor listens again
    after its client is gone, so this is the channel on which a broken connection can be opened again."""
    def __init__(self, port): self.port, self.s = port, None

    def open(self):
        self.close(); self.s = socket.create_connection(('127.0.0.1', self.port), timeout=3)

    def send(self, data):
        if self.s is None: raise OSError('closed')
        self.s.sendall(data)

    def receive(self):
        if self.s is None: raise OSError('closed')
        if not select.select([self.s], [], [], 0)[0]: return b''
        data = self.s.recv(65536)
        if not data: raise EOFError('QEMU closed the connection')
        return data

    def close(self):
        s, self.s = self.s, None
        if s is not None:
            try: s.close()
            except OSError: pass


class Faulty:
    """A channel that goes wrong on request (the calls come from the switch's own thread):
      kill()      the connection ends now (the inner channel is closed; send/receive raise OSError until open())
      stall(s)    nothing is read for s seconds (QEMU's answer is late)
      garbage(n)  the next n reads return lines that are not QMP before the real data
    opened: open() calls that succeeded; lost: kills carried out."""
    def __init__(self, inner): self.inner = inner; self.opened = self.lost = 0; self._kill = False; self._stall = 0.0; self._garbage = 0
    def kill(self): self._kill = True
    def stall(self, seconds): self._stall = time.monotonic() + seconds
    def garbage(self, n): self._garbage = n

    def _check(self):
        if self._kill: self._kill = False; self.lost += 1; self.inner.close()

    def open(self): self.inner.open(); self.opened += 1

    def send(self, data):
        self._check(); self.inner.send(data)

    def receive(self):
        self._check()
        if time.monotonic() < self._stall: return b''
        data = self.inner.receive()
        if self._garbage > 0: self._garbage -= 1; return b'}{ not QMP \xff\r\n[1, 2]\r\n{"return": {}, "id": 999999}\r\n' + data
        return data

    def close(self): self.inner.close()


class IoVm(aurora_vm.Vm):
    """One boot of a prepared desktop disk through an overlay that holds `files` ({guest path: Path | bytes | str}).

    pointer: 'switch' (the launcher since the games round: USB keyboard bound to the display, USB tablet NOT bound, so
    QEMU's active mouse can be switched between the tablet and the PS/2 mouse with `mouse_set`), 'tablet' (the launcher
    before: tablet bound to the display, which always wins), 'ps2' (no USB devices).
    audio: 'ac97' | 'hda' | None; with a wav path the output is captured (48 kHz), else it goes to QEMU's `none` backend.
    Input is sent the way QEMU's own window routes it: to the display's bound devices first (device=video0), else to the
    first handler of the kind (relative events always reach the PS/2 mouse, absolute ones the tablet).
    started(vm): called right after QEMU's start, before this class connects to its own QMP port."""
    def __init__(self, work, disk, files, qmp_port, accel='auto', smp=4, memory=2048, pointer='switch', audio='ac97', wav=None, wav_options='',
                 cmdline=None, width=1920, height=1080, extra=(), started=None, gpu=False):
        quiet_wait()
        self.work = Path(work); self.work.mkdir(parents=True, exist_ok=True)
        self.serial, self.overlay = self.work / 'serial.log', self.work / 'overlay.qcow2'
        for old in (self.serial, self.overlay): old.unlink(missing_ok=True)
        self.staged = overlay_stage.stage(disk, self.overlay, files)
        self.accel = ('whpx' if aurora_vm.whpx_usable() else 'tcg') if accel == 'auto' else accel
        acceleration = ['-accel', 'tcg', '-cpu', 'max'] if self.accel == 'tcg' else ['-accel', 'whpx,kernel-irqchip=' + ('on' if self.accel == 'whpx-apic' or (gpu == 'venus' and aurora_vm.venus_irqchip() == 'on') else 'off'), '-cpu', aurora_vm.CPU]
        qemu, environment, venus_device = aurora_vm.venus_launch() if gpu == 'venus' else (aurora_vm.QEMU, None, None)
        devices = ['-machine', 'q35', '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on', '-boot', 'a',
                   '-drive', f'if=none,id=root,file={self.overlay},format=qcow2', '-device', 'nvme,serial=nexus-root,drive=root',
                   '-netdev', 'user,id=network' + (',hostfwd=' + os.environ['NEXUS_TEST_HOSTFWD'] if os.environ.get('NEXUS_TEST_HOSTFWD') else ''), '-device', 'e1000e,netdev=network', '-vga', 'none',
                   # gpu: the launcher's --gpu mode (virgl; the SDL window stays hidden, as in tests/wine_gfx.py);
                   # gpu='venus': Vulkan on the host GPU as well (aurora_vm.venus_launch)
                   '-device', (venus_device or ('virtio-vga-gl' if gpu else 'virtio-vga')) + ',id=video0', '-display', 'sdl,gl=on' if gpu else 'none']
        self.usb = pointer != 'ps2'; self.pointer = pointer
        self.tablet = pointer in ('switch', 'tablet')
        if self.usb:
            devices += ['-device', 'qemu-xhci,id=xhci', '-device', 'usb-kbd,bus=xhci.0,display=video0',
                        '-device', 'usb-tablet,bus=xhci.0' + (',display=video0' if pointer == 'tablet' else '')]
        self.wav = Path(wav) if wav else None
        if audio:
            if self.wav: self.wav.unlink(missing_ok=True)
            backend = f'wav,id=snd0,path={self.wav},out.frequency=48000' + (',' + wav_options if wav_options else '') if self.wav else 'none,id=snd0'
            devices += ['-audiodev', backend] + (['-device', 'ich9-intel-hda', '-device', 'hda-duplex,audiodev=snd0,use-timer=false'] if audio == 'hda'
                                                 else ['-device', 'AC97,audiodev=snd0'])
        if cmdline: devices += ['-fw_cfg', 'name=opt/nexus/cmdline,string=' + cmdline]
        command = [qemu, *acceleration, '-smp', str(smp), '-m', str(memory), *devices, *extra,
                   '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', '-serial', f'file:{self.serial}',
                   '-qmp', f'tcp:127.0.0.1:{qmp_port},server=on,wait=off', '-no-reboot']
        (self.work / 'cmd.json').write_text(json.dumps([str(c) for c in command], indent=1))
        startup = None
        if gpu and hasattr(subprocess, 'STARTUPINFO'):   # SW_HIDE applies to the SDL window's first ShowWindow
            startup = subprocess.STARTUPINFO(); startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW; startup.wShowWindow = 0
        self.proc = subprocess.Popen([str(c) for c in command], stdout=(self.work / 'qemu.log').open('wb'), stderr=subprocess.STDOUT, startupinfo=startup, env=environment)
        print('VM', self.proc.pid, self.accel, 'smp', smp, 'pointer', pointer, 'audio', audio, ('venus' if gpu == 'venus' else 'gpu') if gpu else 'cpu-rendered', flush=True)
        try: aurora_vm.module('wine_io_nexus_paths', ROOT / 'arch/x86_64/nexus_paths.py').unthrottle(self.proc.pid)
        except Exception: pass
        if started: started(self)     # before the first QMP connection: QEMU waits for the client of a monitor pipe (launcher_input.py)
        self.q = aurora_vm.Qmp(qmp_port); self.width, self.height = width, height; self.pos = [width // 2, height // 2]

    # ---- input through the display's devices
    def send(self, events, keyboard=False):
        arguments = {'events': events}
        if self.usb and (keyboard or self.pointer == 'tablet'): arguments['device'] = 'video0'
        self.q.cmd('input-send-event', arguments)

    def rel(self, dx, dy):
        """One relative report (PS/2 mouse)."""
        events = []
        if dx: events.append({'type': 'rel', 'data': {'axis': 'x', 'value': dx}})
        if dy: events.append({'type': 'rel', 'data': {'axis': 'y', 'value': dy}})
        if events: self.send(events)

    def move(self, dx, dy, step=40, delay=.03):
        while dx or dy:
            sx = max(-step, min(step, dx)); sy = max(-step, min(step, dy)); self.rel(sx, sy); dx -= sx; dy -= sy; time.sleep(delay)

    def move_to(self, x, y, settle=.08):
        """Tablet: an absolute report (QEMU 0..0x7fff per axis -> Aurora pixel); without a tablet: relative steps."""
        if self.tablet:
            ax = -(-x * 0x7fff // (self.width - 1)); ay = -(-y * 0x7fff // (self.height - 1))
            self.send([{'type': 'abs', 'data': {'axis': 'x', 'value': min(0x7fff, ax)}}, {'type': 'abs', 'data': {'axis': 'y', 'value': min(0x7fff, ay)}}])
            time.sleep(settle)
        else: self.move(x - self.pos[0], y - self.pos[1])
        self.pos = [x, y]

    def home(self):
        if self.tablet: self.move_to(0, 0)
        else: self.move(-2600, -1600, step=80, delay=0.01); self.pos = [0, 0]
        time.sleep(0.3)

    def button(self, name, down, settle=.1):
        self.send([{'type': 'btn', 'data': {'button': name, 'down': down}}]); time.sleep(settle)

    def click(self, name='left'): self.button(name, True); self.button(name, False)

    def wheel(self, steps):
        """Wheel clicks: positive = away from the user (QEMU wheel-up button events)."""
        name = 'wheel-up' if steps > 0 else 'wheel-down'
        for _ in range(abs(steps)): self.send([{'type': 'btn', 'data': {'button': name, 'down': True}}]); self.send([{'type': 'btn', 'data': {'button': name, 'down': False}}]); time.sleep(.05)

    def key(self, name, down, settle=.05):
        self.send([{'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': name}}}], keyboard=True); time.sleep(settle)

    def tap(self, *names):
        for name in names: self.key(name, True)
        for name in reversed(names): self.key(name, False)
        time.sleep(.06)

    def mice(self): return self.q.cmd('query-mice')
    def hmp(self, line): return self.q.cmd('human-monitor-command', {'command-line': line})

    def close(self, keep_overlay=False):
        if self.proc.poll() is None:
            try: self.q.cmd('quit')
            except Exception: pass
            try: self.proc.wait(30)
            except subprocess.TimeoutExpired: self.proc.kill(); self.proc.wait()
        if not keep_overlay: self.overlay.unlink(missing_ok=True)


class Conductor:
    """Follows the guest's serial log: wait for lines after a mark, open the runner's gates."""
    def __init__(self, vm, servers=None): self.vm = vm; self.mark = 0; self.servers = servers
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
        m = self.wait(r'AURORA (?:WINDOW|TITLE) app=(\S*) title=(%s) x=(-?\d+) y=(-?\d+)\r?\n' % title, seconds, after)
        return (m.group(1), m.group(2), int(m.group(3)), int(m.group(4))) if m else None

    def shot(self, name):
        try: return self.vm.shot(name)
        except Exception as error: print('screenshot failed', name, error, flush=True); return None

    def gate_wait(self, name, seconds=900):
        """Wait until the runner reaches `gate NAME` (returns the match) - the guest waits until open_gate()."""
        return self.wait(r'\[64\] WR GATE WAIT %s\b' % re.escape(name), seconds, after=0)

    def gate_open(self, name): self.servers.open_gate(name)

    def end(self, tag):
        m = re.search(r'\[64\] WR END tag=%s status=(\S+) ms=(\d+)' % re.escape(tag), self.log()); return (m.group(1), int(m.group(2))) if m else (None, None)

    def output(self, tag): return '\n'.join(re.findall(r'\[64\] WR %s\| ([^\r\n]*)' % re.escape(tag), self.log()))


def wi_lines(text):
    """[(kind, test, detail)] of the WI lines in a program's output."""
    return [(m.group(1), m.group(2), m.group(3)) for m in re.finditer(r'WI (PASS|FAIL|INFO) ([^:\r\n]+): ([^\r\n]*)', text)]


# ---------------------------------------------------------------- captured audio
def load_wav(path):
    """(samples[n, channels] in -1..1, rate) of a QEMU wav capture (also when QEMU did not finalize the header)."""
    wav_check = aurora_vm.module('wine_io_wav_check', ROOT / 'arch/x86_64/wav_check.py')
    samples, rate, _ = wav_check.load(path); return samples, rate


def tone_tracks(samples, rate, frequencies, window_s=0.02, step_s=0.01):
    """Least-squares amplitudes of the given sine frequencies in sliding windows.
    Returns (times, {hz: amplitude[n_windows, channels]}, residual_rms[n_windows, channels])."""
    import numpy as np
    n = int(rate * window_s); step = int(rate * step_s); t = np.arange(n)
    basis = np.stack([f(2 * np.pi * hz * t / rate) for hz in frequencies for f in (np.sin, np.cos)], axis=1)
    pinv = np.linalg.pinv(basis); starts = np.arange(0, max(0, len(samples) - n), step)
    amplitude = {hz: np.zeros((len(starts), samples.shape[1])) for hz in frequencies}; residual = np.zeros((len(starts), samples.shape[1]))
    for channel in range(samples.shape[1]):
        x = samples[:, channel]
        for i, s in enumerate(starts):
            w = x[s:s + n]; c = pinv @ w; residual[i, channel] = float(np.sqrt(np.mean((w - basis @ c) ** 2)))
            for k, hz in enumerate(frequencies): amplitude[hz][i, channel] = float(np.hypot(c[2 * k], c[2 * k + 1]))
    return starts / rate, amplitude, residual


def tone_summary(times, track, residual, expected, threshold=0.5, edge_s=0.06):
    """One tone's presence in the capture: where it is at least threshold*expected (per channel max), its longest run,
    dropouts inside the span, the amplitude range and the worst residual away from the edges of the runs."""
    import numpy as np
    level = track.max(axis=1); present = level >= expected * threshold
    if not present.any(): return {'present_s': 0.0, 'runs': [], 'longest_s': 0.0, 'gaps': 0, 'gap_s': 0.0}
    step = float(times[1] - times[0]) if len(times) > 1 else 0.01
    padded = np.concatenate(([False], present, [False])); edges = np.flatnonzero(padded[1:] != padded[:-1])
    runs = [(int(a), int(b)) for a, b in zip(edges[::2], edges[1::2])]
    first, last = runs[0][0], runs[-1][1]; inner = present[first:last]
    gap_windows = int((~inner).sum()); edge = max(1, int(edge_s / step)); steady = []
    for a, b in runs:
        if b - a > 2 * edge: steady += list(range(a + edge, b - edge))
    steady = np.array(steady, dtype=int)
    return {'start_s': round(float(times[first]), 3), 'end_s': round(float(times[last - 1]) + step, 3), 'present_s': round(float(present.sum()) * step, 3),
            'runs': [(round(float(times[a]), 3), round((b - a) * step, 3)) for a, b in runs][:12], 'run_count': len(runs),
            'longest_s': round(max(b - a for a, b in runs) * step, 3), 'gaps': len(runs) - 1, 'gap_s': round(gap_windows * step, 3),
            'amplitude': [round(float(level[steady].min()), 4), round(float(level[steady].max()), 4)] if len(steady) else None,
            'left_right': [round(float(track[steady, 0].mean()), 4), round(float(track[steady, -1].mean()), 4)] if len(steady) else None,
            'residual_max': round(float(residual[steady].max()), 5) if len(steady) else None,
            'residual_p99': round(float(np.percentile(residual[steady], 99)), 5) if len(steady) else None}
