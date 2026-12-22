"""arch/x86_64/launcher_input.py without a guest: the launcher's monitor channel and the pointer switch's behaviour
when things go wrong (host only; Windows).

    python -I tests/test_launcher_input.py WORK [--no-qemu] [--qmp-port 4968]

fake   a monitor on a named pipe made the way QEMU makes its own (one instance, 2 KiB buffers, blocking writes) that
       speaks the QMP the switch uses, and a serial log this test writes: connection, the log of the session before,
       lock on/off, an event flood (the monitor's writes must never wait: QEMU's block the VM), commands without an
       answer, error replies, lines that are not QMP, the active mouse changed behind the switch's back, exceptions
       inside the thread, stop() while a lock lasts, the monitor going away, a pipe that never appears.
qemu   the same against QEMU itself - a process without a guest (no disk, 64 MiB, TCG: the firmware finds nothing to
       boot and idles, which keeps QEMU's main loop turning as a running guest does; not a VM boot): launcher_input.launch_arguments() gives QEMU no listening TCP socket; QEMU waits for the pipe's client;
       nobody else can open the pipe, also not after the launcher let go; faults on the pipe; stop() while locked makes
       the tablet the active mouse; and, on the TCP channel only tests use (wine_io_vm.TcpChannel on --qmp-port + 1),
       the connection killed while a lock lasts: the switch opens it again and the state is right, during the lock and
       after it.
motion the pointer at the monitor's rate (PointerMotion, MotionChannel): where a point of the window is in the guest's
       picture, the refresh rate and the kernel options, then against QEMU itself a pointer that this test moves: the
       positions a second, a pause while a program has the pointer locked, QEMU killed, the socket's directory gone.
Result: WORK/result.json."""
from pathlib import Path
import argparse
import json
import os
import socket
import subprocess
import sys
import threading
import time
import _winapi

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import aurora_vm  # noqa: E402
import wine_io_vm as io  # noqa: E402

ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path); ap.add_argument('--no-qemu', action='store_true'); ap.add_argument('--qmp-port', type=int, default=4968)
args = ap.parse_args(); WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
li = aurora_vm.module('launcher_input_test', ROOT / 'arch/x86_64/launcher_input.py')
checks = []; result = {'test': 'launcher_input', 'passed': False, 'checks': checks}
PIPE = '\\\\.\\pipe\\'
LOCK_ON, LOCK_OFF = b'[64] AURORA CONSTRAINT lock on surface=7 app=wiinput64.exe\r\n', b'[64] AURORA CONSTRAINT lock off\r\n'


def check(part, name, ok, detail=''):
    checks.append({'part': part, 'check': name, 'ok': bool(ok), 'detail': str(detail)[:700]})
    print('%s %-5s %s%s' % ('PASS' if ok else 'FAIL', part, name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)
    return bool(ok)


def until(condition, seconds=3.0):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if condition(): return True
        time.sleep(0.01)
    return bool(condition())


class Log:
    """The serial log the switch follows."""
    def __init__(self, path, old=b''): self.path = path; path.write_bytes(old)
    def add(self, data):
        with self.path.open('ab') as f: f.write(data)
    def restart(self, data=b''): self.path.write_bytes(data)


class FakeMonitor(threading.Thread):
    """Like QEMU 9.1 on a Windows pipe: it takes a byte at a time, a command is complete with its closing brace, and any
    byte that is in the pipe from then until the answer is written (a newline after the command, the next command sent
    too early) hangs the monitor for good (QEMU's main loop spins on the pipe it cannot read): `hung`, nothing is
    answered any more. late: seconds the next command's answer takes."""
    def __init__(self, name):
        super().__init__(daemon=True)
        self.handle = _winapi.CreateNamedPipe(PIPE + name, _winapi.PIPE_ACCESS_DUPLEX, 0, 1, 2048, 2048, 5000, _winapi.NULL)
        self.mice = [{'name': 'QEMU PS/2 Mouse', 'index': 2, 'current': True, 'absolute': False}, {'name': 'QEMU HID Tablet', 'index': 3, 'current': False, 'absolute': True}]
        self.commands = []; self.sets = []; self.late = 0.0; self.refuse = 0; self.hung = None; self.outbox = []; self.longest_write = 0.0; self.written = 0
        self.client_gone = None; self.done = threading.Event(); self.start()

    def current(self): return next(m['name'] for m in self.mice if m['current'])
    def set_current(self, index):
        for m in self.mice: m['current'] = m['index'] == index

    def write(self, data):
        begin = time.monotonic(); _winapi.WriteFile(self.handle, data); self.longest_write = max(self.longest_write, time.monotonic() - begin); self.written += len(data)

    def command(self, message):
        name = message.get('execute'); self.commands.append(name)
        late, self.late = self.late, 0.0; end = time.monotonic() + late
        while True:                                                                # the monitor is suspended until the answer is out
            if _winapi.PeekNamedPipe(self.handle, 0)[0]: self.hung = 'a byte in the pipe while %s was not answered yet' % name; return
            if time.monotonic() >= end: break
            time.sleep(0.002)
        if self.refuse > 0: self.refuse -= 1; reply = {'error': {'class': 'GenericError', 'desc': 'injected'}}
        elif name == 'qmp_capabilities': reply = {'return': {}}
        elif name == 'query-mice': reply = {'return': self.mice}
        elif name == 'human-monitor-command': index = int(message['arguments']['command-line'].split()[1]); self.set_current(index); self.sets.append(index); reply = {'return': ''}
        else: reply = {'error': {'class': 'CommandNotFound', 'desc': name}}
        if 'id' in message: reply['id'] = message['id']
        self.write(json.dumps(reply).encode() + b'\r\n')

    def run(self):
        try:
            try: _winapi.ConnectNamedPipe(self.handle)
            except OSError as error:
                if error.winerror != 535: raise                                    # ERROR_PIPE_CONNECTED: the client was faster
            self.write(b'{"QMP": {"version": {"qemu": {"micro": 0, "minor": 1, "major": 9}, "package": "fake"}, "capabilities": ["oob"]}}\r\n'); buffer = b''
            while not self.done.is_set():
                while self.outbox: self.write(self.outbox.pop(0))
                available = _winapi.PeekNamedPipe(self.handle, 0)[0]
                if not available: time.sleep(0.002); continue
                buffer += _winapi.ReadFile(self.handle, 1)[0]
                try: message = json.loads(buffer)
                except ValueError: continue
                buffer = b''; self.command(message)
                while self.hung and not self.done.is_set(): time.sleep(0.05)
        except OSError as error: self.client_gone = (self.current(), type(error).__name__)
        finally: _winapi.CloseHandle(self.handle)


def fake_part():
    P = 'fake'; work = WORK / 'fake'; work.mkdir(exist_ok=True)
    # ---- the launcher's arguments
    one, two = li.pipe_name(), li.pipe_name(); arguments = li.launch_arguments(one); text = ' '.join(arguments).replace('nexus.cursor=host', '').lower()
    check(P, 'launch_arguments: a pipe chardev and a control monitor on it, no socket of any kind (%s)' % ' '.join(arguments[:4]),
          arguments[:4] == ['-chardev', 'pipe,id=nexusqmp,path=' + one, '-mon', 'chardev=nexusqmp,mode=control'] and '-qmp' not in arguments and not any(w in text for w in ('tcp', 'socket', 'telnet', 'port', 'host', '127.0.0.1', 'localhost')), arguments)
    check(P, 'the pipe\'s name is random: 128 bits, new per start', one != two and len(one.split('-')[-1]) == 32 and int(one.split('-')[-1], 16) >= 0, (one, two))
    source = (ROOT / 'arch/x86_64/launcher_input.py').read_text(encoding='utf-8')
    check(P, 'launcher_input.py has no network code (its one socket is a local one, AF_UNIX) and build.py asks for no port', not any(w in source for w in ('create_connection', '.bind(', '.listen(', 'AF_INET6', 'free_port'))
          and source.count('.connect(') == 1 and 'winsock.socket(1, 1, 0)' in source
          and 'free_port' not in (ROOT / 'arch/x86_64/build.py').read_text(encoding='utf-8'), '')

    # ---- a session: connection, the old log, lock on/off
    name = li.pipe_name(); log = Log(work / 'serial.log', b'[64] AURORA READY\r\n' + LOCK_ON); monitor = FakeMonitor(name); alive = [True]; notes = []
    switch = li.PointerSwitch(log.path, li.PipeChannel(name), alive=lambda: alive[0], log=notes.append); switch.start()
    check(P, 'the switch connects to the pipe and negotiates', switch.wait_connected(5) and until(lambda: 'query-mice' in monitor.commands), monitor.commands[:4])
    check(P, 'its first act: the tablet is the active mouse (the PS/2 mouse is until the guest polls the tablet)', until(lambda: monitor.current() == 'QEMU HID Tablet') and monitor.sets == [3], monitor.sets)
    time.sleep(0.8)
    check(P, 'a lock line in the log of the session before does not count', monitor.current() == 'QEMU HID Tablet' and not switch.locked and monitor.sets == [3], monitor.sets)
    log.restart(b'[64] boot\r\n[64] AURORA READY\r\n'); time.sleep(0.3); begin = time.monotonic(); log.add(LOCK_ON)
    on = until(lambda: monitor.current() == 'QEMU PS/2 Mouse'); took = time.monotonic() - begin
    check(P, 'lock on in the new log: the PS/2 mouse is active after %.0f ms' % (took * 1000), on and took < 0.5, monitor.sets)
    log.add(LOCK_OFF); check(P, 'lock off: the tablet again', until(lambda: monitor.current() == 'QEMU HID Tablet'), monitor.sets)
    log.add(LOCK_ON + b'[64] AURORA READY\r\n'); time.sleep(0.4)
    check(P, 'AURORA READY after a lock line (the session started again) ends the lock', monitor.current() == 'QEMU HID Tablet' and not switch.locked, monitor.sets)

    # ---- events: the monitor's writes never wait
    event = b'{"timestamp": {"seconds": 1795000000, "microseconds": 1}, "event": "RTC_CHANGE", "data": {"offset": 0, "qom-path": "/machine/unattached/device[7]"}}\r\n'
    written = monitor.written; monitor.longest_write = 0.0; monitor.outbox.extend([event] * 600)
    flood = until(lambda: not monitor.outbox and monitor.written >= written + 600 * len(event), 10)
    check(P, '600 events (%d KiB, the pipe holds 2): all read, the monitor\'s longest write took %.0f ms' % (600 * len(event) // 1024, monitor.longest_write * 1000), flood and monitor.longest_write < 0.3, (len(monitor.outbox), monitor.longest_write))
    log.add(LOCK_ON); check(P, 'and the switch still follows the log (lock on)', until(lambda: monitor.current() == 'QEMU PS/2 Mouse'), monitor.sets)

    # ---- faults while a lock lasts, all on the one connection
    time.sleep(0.6); errors = switch.errors; count = len(monitor.commands); monitor.late = 7.0
    noted = until(lambda: switch.errors > errors, 8); during = len(monitor.commands) - count; monitor.set_current(3)
    check(P, 'an answer that takes 7 s (the switch waits 5): noted, and nothing is sent while QEMU owes the answer (%d command in that time)' % during,
          noted and during == 1 and not monitor.hung and switch.is_alive(), (switch.events[-3:], monitor.hung))
    check(P, 'when it came the work goes on: the active mouse, changed behind its back, is put right', until(lambda: monitor.current() == 'QEMU PS/2 Mouse', 6) and not monitor.hung, (monitor.sets[-3:], monitor.hung))
    errors = switch.errors; monitor.refuse = 3
    check(P, 'three error replies: noted', until(lambda: switch.errors >= errors + 3, 5), switch.events[-3:])
    monitor.outbox.extend([b'}{ this is not QMP \xff\r\n', b'[1, 2, 3]\r\n', b'{"return": {}, "id": 99999999}\r\n', b'\r\n', b'{"return": [], "id": 1}\r\n'] * 5)
    until(lambda: not monitor.outbox); monitor.set_current(3)
    check(P, 'lines that are not QMP and answers nobody asked for: skipped, the PS/2 mouse is active again', until(lambda: monitor.current() == 'QEMU PS/2 Mouse', 4), monitor.sets[-3:])
    real_scan = switch.scan; raised = [0]

    def broken_scan():
        if raised[0] < 5: raised[0] += 1; raise RuntimeError('injected into the thread')
        return real_scan()

    errors = switch.errors; switch.scan = broken_scan
    check(P, 'five exceptions inside the thread\'s own code: noted, the thread lives', until(lambda: raised[0] == 5 and switch.errors >= errors + 5) and switch.is_alive(), switch.events[-3:])
    log.add(LOCK_OFF); off = until(lambda: monitor.current() == 'QEMU HID Tablet'); log.add(LOCK_ON); on = until(lambda: monitor.current() == 'QEMU PS/2 Mouse')
    check(P, 'after all of it the switch works (off, on) on the same connection: opened %d time(s), %d errors noted, %d commands, never a byte too many in the pipe' % (switch.opens, switch.errors, len(monitor.commands)),
          off and on and switch.opens == 1 and switch.is_alive() and not monitor.hung, (switch.events[-4:], monitor.hung))

    # ---- stop() while the lock lasts
    begin = time.monotonic(); switch.stop(); took = time.monotonic() - begin; until(lambda: monitor.client_gone is not None, 2)
    check(P, 'stop() while a program holds the lock: the tablet is the active mouse when the launcher lets go (%.0f ms)' % (took * 1000),
          not switch.is_alive() and switch.released and monitor.client_gone and monitor.client_gone[0] == 'QEMU HID Tablet' and took < 2, (monitor.client_gone, switch.events[-3:]))
    check(P, 'the launcher\'s end is closed when the thread ends (a write of the monitor fails at once instead of waiting)', monitor.client_gone and monitor.client_gone[1] == 'BrokenPipeError', monitor.client_gone)
    result['fake_notes'] = notes[:60]

    # ---- the monitor goes away (QEMU ends); a pipe that never appears
    name = li.pipe_name(); log = Log(work / 'serial2.log'); monitor = FakeMonitor(name); alive = [True]
    switch = li.PointerSwitch(log.path, li.PipeChannel(name), alive=lambda: alive[0]); switch.start(); until(lambda: monitor.current() == 'QEMU HID Tablet')
    monitor.done.set(); monitor.join(2); time.sleep(0.5); broke = switch.is_alive() and any('broke' in e[1] for e in switch.events); alive[0] = False
    check(P, 'the monitor closes while the VM is said to run: noted, the thread keeps trying; when the VM is gone the thread ends', broke and until(lambda: not switch.is_alive(), 3), switch.events[-4:])
    alive = [True]; switch = li.PointerSwitch(log.path, li.PipeChannel(li.pipe_name()), alive=lambda: alive[0]); switch.start(); begin = time.monotonic()
    never = switch.wait_connected(1.5); waited = time.monotonic() - begin; alive[0] = False; begin = time.monotonic(); gone = switch.wait_connected(30); quick = time.monotonic() - begin
    check(P, 'a pipe that never appears: wait_connected() says no after its time (%.1f s), and at once when the VM ended (%.2f s) - build.py then starts the VM without the switch' % (waited, quick),
          not never and 1.4 < waited < 2.5 and not gone and quick < 0.5, (never, waited, gone, quick))
    switch.stop()


class TestPointer:
    """A host pointer that moves with every look at it, on a circle inside the picture."""
    def __init__(self): self.looks = 0; self.still = False; self.surfaces = set()
    def position(self, surface):
        self.surfaces.add(surface)
        if not self.still: self.looks += 1
        return 100 + self.looks % 700, 100 + self.looks % 500


def motion_part():
    P = 'motion'; work = WORK / 'motion'; work.mkdir(exist_ok=True); at = li.surface_position; full = (1920, 1080)
    check(P, 'a point of the window -> a pixel of the guest\'s picture: same size, half size, with bars beside and above it, beside the picture, no window',
          at(0, 0, 1920, 1080, full) == (0, 0) and at(1919, 1079, 1920, 1080, full) == (1919, 1079) and at(480, 270, 960, 540, full) == (960, 540)
          and at(100, 0, 2120, 1080, full) == (0, 0) and at(99, 0, 2120, 1080, full) is None and at(0, 50, 1920, 1180, full) == (0, 0) and at(0, 1130, 1920, 1180, full) is None
          and at(5, 5, 0, 0, full) is None, at(480, 270, 960, 540, full))
    before = os.environ.get('NEXUS_REFRESH'); options = {}
    try:
        for value in ('144', '9999', '60', None):
            if value is None: os.environ.pop('NEXUS_REFRESH', None)
            else: os.environ['NEXUS_REFRESH'] = value
            options[value] = (li.monitor_refresh(), li.kernel_options())
    finally:
        if before is None: os.environ.pop('NEXUS_REFRESH', None)
        else: os.environ['NEXUS_REFRESH'] = before
    check(P, 'NEXUS_REFRESH decides the rate, nonsense is no rate; else Windows says it (%d Hz here)' % options[None][0], options['144'][0] == 144 and options['144'][1].endswith(' nexus.refresh=144')
          and options['9999'][0] == 0 and 'nexus.refresh' not in options['9999'][1] and (options[None][0] == 0 or 24 <= options[None][0] <= 500) and all(o[1].startswith(li.KERNEL_OPTION + ' nexus.cursor=host') for o in options.values()), options)
    if args.no_qemu: return
    channel = li.MotionChannel(); more = channel.arguments(); name = li.pipe_name(); log = Log(work / 'serial.log')
    check(P, 'the motion monitor is a local socket in a new directory of the temporary folder', more[:1] == ['-chardev'] and more[1] == 'socket,id=nexusmotion,path=' + channel.path + ',server=on,wait=off' and Path(channel.directory).is_dir(), more)
    proc = subprocess.Popen([str(aurora_vm.QEMU), '-accel', 'tcg', '-machine', 'q35', '-m', '64', '-nodefaults', '-display', 'none', '-device', 'qemu-xhci,id=xhci', '-device', 'usb-tablet,bus=xhci.0'] + li.launch_arguments(name) + more,
                            stdout=(work / 'qemu.log').open('wb'), stderr=subprocess.STDOUT)
    try:
        switch = li.PointerSwitch(log.path, li.PipeChannel(name), alive=lambda: proc.poll() is None); switch.start(); connected = switch.wait_connected(20)
        pointer = TestPointer(); notes = []; rate = 240
        motion = li.PointerMotion(channel, rate, surface=lambda: switch.layouts[-1] if switch.layouts else None, paused=lambda: switch.locked, alive=lambda: proc.poll() is None, pointer=lambda: pointer, log=notes.append)
        motion.start(); time.sleep(1.0)
        check(P, 'nothing is sent before the desktop has printed the size of its picture', connected and motion.is_alive() and motion.sent == 0 and not pointer.looks, (motion.sent, motion.error))
        log.add(b'[64] AURORA LAYOUT Virtual-1 on 1920x1080@240 at 0,0 size 1920x1080 scale=100 primary=1 mirror=-\r\n'); until(lambda: motion.sent > 0, 5)
        first = motion.sent; begin = time.monotonic(); time.sleep(2.0); sent = (motion.sent - first) / (time.monotonic() - begin)
        check(P, 'a moving pointer reaches QEMU\'s tablet %.0f times a second (asked: %d)' % (sent, rate), sent >= 0.85 * rate and sent <= 1.1 * rate and pointer.surfaces == {(1920, 1080)} and not notes, (sent, notes, motion.error))
        pointer.still = True; time.sleep(0.3); first = motion.sent; time.sleep(0.6)
        check(P, 'a resting pointer: nothing is sent', motion.sent == first and motion.is_alive(), motion.sent - first)
        pointer.still = False; log.add(LOCK_ON); until(lambda: switch.locked); time.sleep(0.1); first = motion.sent; time.sleep(0.5); paused = motion.sent - first
        log.add(LOCK_OFF); check(P, 'a program locks the pointer: nothing is sent until it lets go', paused == 0 and until(lambda: motion.sent > first + 20, 5), (paused, motion.sent - first))
        check(P, 'the QEMU process listens on no TCP port', not listeners(proc.pid), listeners(proc.pid))
        proc.kill(); proc.wait(10)
        check(P, 'QEMU is gone: the thread ends by itself, without a word, and the socket\'s directory with it', until(lambda: not motion.is_alive(), 5) and not notes and not Path(channel.directory).exists(), (notes, motion.error))
        motion.stop(); switch.stop()
        # a socket nobody serves
        channel = li.MotionChannel(); motion = li.PointerMotion(channel, rate, surface=lambda: full, paused=lambda: False, pointer=TestPointer, log=notes.append); motion.start(); time.sleep(0.5)
        waiting = motion.is_alive() and motion.sent == 0; begin = time.monotonic(); motion.stop()
        check(P, 'a socket that never appears: the thread waits, and stop() ends it at once', waiting and not motion.is_alive() and time.monotonic() - begin < 1 and not Path(channel.directory).exists(), (motion.error, notes))
    finally:
        if proc.poll() is None: proc.kill()
        proc.wait(10); channel.close()


def listeners(pid):
    """TCP ports the process listens on (netstat)."""
    out = subprocess.run(['netstat', '-ano', '-p', 'TCP'], capture_output=True, text=True).stdout; ports = set()
    for line in out.splitlines():
        words = line.split()
        if len(words) >= 5 and words[0] == 'TCP' and words[3] == 'LISTENING' and words[4] == str(pid): ports.add(int(words[1].rsplit(':', 1)[1]))
    return ports


def qemu_part():
    P = 'qemu'; work = WORK / 'qemu'; work.mkdir(exist_ok=True); io.quiet_wait()
    machine = [str(aurora_vm.QEMU), '-accel', 'tcg', '-machine', 'q35', '-m', '64', '-nodefaults', '-display', 'none', '-device', 'qemu-xhci,id=xhci', '-device', 'usb-tablet,bus=xhci.0']
    harness_port, tcp_port = args.qmp_port, args.qmp_port + 1

    def stop(proc):
        if proc.poll() is None: proc.kill()
        proc.wait(10)

    def mice(q): return q.cmd('query-mice')
    def current(q): return next((m['name'] for m in mice(q) if m.get('current')), None)

    # ---- the launcher's arguments alone: no TCP listener
    name = li.pipe_name(); log = Log(work / 'serial0.log')
    proc = subprocess.Popen(machine + li.launch_arguments(name), stdout=(work / 'qemu0.log').open('wb'), stderr=subprocess.STDOUT)
    try:
        switch = li.PointerSwitch(log.path, li.PipeChannel(name), alive=lambda: proc.poll() is None); switch.start()
        connected = switch.wait_connected(20); first = until(lambda: switch.polls >= 4, 10)
        check(P, 'QEMU with the launcher\'s arguments: the switch connects through the pipe and QEMU answers it (%d polls so far; %s)' % (switch.polls, [e[1] for e in switch.events]),
              connected and first and not switch.errors and switch.switches <= 1, (switch.events, switch.error))
        ports = listeners(proc.pid)
        check(P, 'that QEMU process listens on no TCP port at all (netstat)', proc.poll() is None and not ports, ports)
        switch.stop(); check(P, 'stop(): the thread ends, QEMU runs on', not switch.is_alive() and proc.poll() is None, '')
    finally: stop(proc)

    # ---- with the test's own two TCP monitors beside the pipe
    name = li.pipe_name(); log = Log(work / 'serial1.log')
    command = machine + li.launch_arguments(name) + ['-qmp', f'tcp:127.0.0.1:{harness_port},server=on,wait=off', '-qmp', f'tcp:127.0.0.1:{tcp_port},server=on,wait=off']
    proc = subprocess.Popen(command, stdout=(work / 'qemu1.log').open('wb'), stderr=subprocess.STDOUT); q = None
    try:
        time.sleep(2.0); refused = False
        try: socket.create_connection(('127.0.0.1', harness_port), timeout=1).close()
        except OSError: refused = True
        check(P, 'QEMU waits for the pipe\'s client: two seconds after its start it has not got to its later options (the test\'s TCP monitor is not there)', refused and proc.poll() is None and not listeners(proc.pid), listeners(proc.pid))
        faulty = io.Faulty(li.PipeChannel(name)); switch = li.PointerSwitch(log.path, faulty, alive=lambda: proc.poll() is None); switch.start()
        connected = switch.wait_connected(20); q = aurora_vm.Qmp(harness_port)
        check(P, 'with the launcher connected QEMU goes on; the tablet becomes the active mouse', connected and until(lambda: current(q) == 'QEMU HID Tablet', 10) and {m['name'] for m in mice(q)} >= {'QEMU HID Tablet', 'QEMU PS/2 Mouse'}, mice(q))
        busy = None
        try: _winapi.CloseHandle(_winapi.CreateFile(PIPE + name, _winapi.GENERIC_READ | _winapi.GENERIC_WRITE, 0, _winapi.NULL, _winapi.OPEN_EXISTING, 0, _winapi.NULL))
        except OSError as error: busy = error.winerror
        check(P, 'a second client cannot open the pipe (ERROR_PIPE_BUSY 231)', busy == 231, busy)
        begin = time.monotonic(); log.add(LOCK_ON); on = until(lambda: current(q) == 'QEMU PS/2 Mouse', 5); took = time.monotonic() - begin
        check(P, 'lock on: QEMU\'s active mouse is the PS/2 mouse after %.0f ms' % (took * 1000), on and took < 1.0, mice(q))
        errors = switch.errors; faulty.stall(6.5); faulty.garbage(4)
        noted = until(lambda: switch.errors > errors, 8); q.cmd('human-monitor-command', {'command-line': 'mouse_set %d' % next(m['index'] for m in mice(q) if m['absolute'])})
        check(P, 'pipe, while locked: an answer that is 6.5 s late and lines that are not QMP are noted; the active mouse, set to the tablet behind its back, is the PS/2 mouse again - same connection',
              noted and until(lambda: current(q) == 'QEMU PS/2 Mouse', 8) and faulty.opened == 1 and switch.is_alive(), (switch.events[-4:], mice(q)))
        log.add(LOCK_OFF); off = until(lambda: current(q) == 'QEMU HID Tablet', 5); log.add(LOCK_ON); on = until(lambda: current(q) == 'QEMU PS/2 Mouse', 5)
        check(P, 'lock off: the tablet; on: the PS/2 mouse', off and on, mice(q))
        switch.stop()
        check(P, 'stop() while locked (the launcher\'s way out): the tablet is QEMU\'s active mouse, the VM runs on', switch.released and current(q) == 'QEMU HID Tablet' and proc.poll() is None, (switch.events[-3:], mice(q)))
        after = None
        try: _winapi.CloseHandle(_winapi.CreateFile(PIPE + name, _winapi.GENERIC_READ | _winapi.GENERIC_WRITE, 0, _winapi.NULL, _winapi.OPEN_EXISTING, 0, _winapi.NULL))
        except OSError as error: after = error.winerror
        q.cmd('query-version')
        check(P, 'after the launcher let go nobody can open the pipe (error %s) and QEMU is not held up by it' % after, after in (231, 2), after)

        # ---- the TCP channel of the tests: the connection is killed while a lock lasts
        log.restart(b'[64] AURORA READY\r\n'); faulty = io.Faulty(io.TcpChannel(tcp_port)); switch = li.PointerSwitch(log.path, faulty, alive=lambda: proc.poll() is None); switch.start()
        switch.wait_connected(10); log.add(LOCK_ON); on = until(lambda: current(q) == 'QEMU PS/2 Mouse', 5)
        check(P, 'TCP channel: lock on, the PS/2 mouse is active', on and faulty.opened == 1, mice(q))
        faulty.kill(); lost = until(lambda: faulty.lost == 1, 3); q.cmd('human-monitor-command', {'command-line': 'mouse_set %d' % next(m['index'] for m in mice(q) if m['absolute'])})
        again = until(lambda: faulty.opened == 2, 8); relative = until(lambda: current(q) == 'QEMU PS/2 Mouse', 5)
        check(P, 'the connection is killed while the lock lasts: the switch opens the channel again (%s) and the PS/2 mouse is active again (it was set to the tablet meanwhile)' % [e[1] for e in switch.events[-3:]],
              lost and again and relative and switch.is_alive(), (switch.events[-5:], mice(q)))
        faulty.kill(); log.add(LOCK_OFF); again = until(lambda: faulty.opened == 3, 8)
        check(P, 'killed again, and the lock ends while the channel is down: after the new connection the tablet is active', again and until(lambda: current(q) == 'QEMU HID Tablet', 5), (switch.events[-5:], mice(q)))
        log.add(LOCK_ON); until(lambda: current(q) == 'QEMU PS/2 Mouse', 5); faulty.kill(); until(lambda: faulty.lost == 3, 3); switch.stop()
        check(P, 'killed while locked and stop() right after: the tablet is active when the thread ends', not switch.is_alive() and switch.released and current(q) == 'QEMU HID Tablet', (switch.events[-5:], mice(q)))
        result['qemu_notes'] = switch.events[-40:]

        # ---- QEMU ends
        switch = li.PointerSwitch(log.path, io.TcpChannel(tcp_port), alive=lambda: proc.poll() is None); switch.start(); switch.wait_connected(10); time.sleep(0.6)
        try: q.cmd('quit')
        except Exception: pass
        proc.wait(10)
        check(P, 'QEMU ends: the thread ends by itself', until(lambda: not switch.is_alive(), 3), switch.events[-3:])
    finally:
        stop(proc)


try:
    fake_part()
    motion_part()
    if not args.no_qemu: qemu_part()
    result['passed'] = all(c['ok'] for c in checks)
finally:
    result['failed'] = [c for c in checks if not c['ok']]
    (WORK / 'result.json').write_text(json.dumps(result, indent=1) + '\n')
print('PASS launcher_input.py (%d checks)' % len(checks) if result['passed'] else 'FAIL launcher_input.py: %d of %d checks failed' % (len(result['failed']), len(checks)))
sys.exit(0 if result['passed'] else 1)
