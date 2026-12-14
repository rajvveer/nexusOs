"""The desktop launcher's part of mouse capture for games (games round, io).

The seamless pointer of the QEMU window is a USB tablet (absolute): the host mouse is never grabbed, so motion stops at
the window's edge - a game's mouselook cannot turn freely. A relative device does that (QEMU grabs the host mouse and
delivers unlimited relative motion), but it is not seamless. The launcher therefore keeps both: the machine has the
tablet and the PS/2 mouse every PC has, the tablet is NOT bound to the display (a bound device always wins QEMU's
routing; the launcher's `usb-tablet,bus=xhci.0` has no display=), and QEMU's active mouse is switched while the guest
runs:

  * Aurora prints "[64] AURORA CONSTRAINT lock on ..." / "... lock off" to the console (the serial log) when a program's
    pointer lock (zwp_locked_pointer_v1: a Windows game hiding and clipping the cursor, a browser's Pointer Lock)
    starts and ends;
  * PointerSwitch follows the serial log and tells QEMU through its monitor (QMP: HMP `mouse_set N`, the index from
    `query-mice`): the relative PS/2 mouse while a lock lasts, the tablet otherwise. It also checks that state again
    twice a second during a lock and every two seconds otherwise (the guest activates USB devices itself when it first
    polls them).

What the user sees: when a game captures the mouse, QEMU's window shows the host cursor again; one click inside the window
grabs the mouse ("Press Ctrl+Alt+G to release grab" in the title) and mouselook is free; Ctrl+Alt+G releases it; when the
game releases the pointer (menu, Alt+Tab, exit, Super+D in Aurora) the seamless tablet is back by itself.
Aurora tells the user (a notice) when a click is needed: the launcher passes the kernel option nexus.pointer=switch.

The monitor channel. QMP has no authentication and can run host commands (`migrate "exec:..."`), so the launcher gives
the user's VM no TCP monitor: a web page in the host's browser can reach 127.0.0.1 ports. The channel is a Windows named
pipe with a random name (launch_arguments: `-chardev pipe` + `-mon mode=control`; PipeChannel is its client):
  * QEMU creates the pipe with ONE instance, waits for its client before it starts the machine (the VM does not run
    before the launcher is connected: build.py starts the VM again without the switch when that fails) and never
    listens again. The launcher is that one client; every later open fails with ERROR_PIPE_BUSY, also after the
    launcher's end was closed. A pipe cannot be opened from a web page, and another local user has no write access
    (default security: full access for the owner, the system and administrators).
  * There is nothing to connect to a second time, so PointerSwitch never gives its end up while the VM runs: a command
    that fails, an answer that comes late or is not JSON, an error reply are noted and the work goes on on the same
    connection (replies are matched by id); nothing ends the thread but stop() or the VM's exit. Only when the channel
    itself breaks does it open it again (possible with the TCP channel of the tests; QEMU's pipe breaks only when QEMU
    ends).
  * QEMU writes to the pipe with a blocking call: an open pipe nobody reads would stop the whole VM once 2 KiB of
    events are queued. The thread reads everything as it comes, and whenever it ends - for any reason - it closes
    its end (QEMU's writes to a closed pipe fail at once).
  * QEMU 9.1 reads a Windows pipe from a polling callback of its main loop, and that callback reports "busy" for as
    long as bytes are in the pipe that the monitor does not take - which is the case from the moment a command is
    complete until it is answered (the monitor is suspended meanwhile). The main loop then runs nothing else, the
    answer included: the VM hangs (seen: a newline sent after the command's closing brace was enough, no monitor of
    that QEMU answered again). So a command is sent as the JSON object alone, and never before the answer to the one
    before has arrived, however late (Qmp.cmd / Qmp.waiting); a command is not repeated after a timeout.
  * stop() (every way out of build.py's launch loop) makes the tablet QEMU's active mouse again before the channel is
    closed, if the VM still runs. Not covered: the launcher process killed outright while a program holds the lock
    and the VM runs on - QEMU keeps the relative mouse (the pointer works, with QEMU's grab instead of seamlessly)
    until the VM is started again.

    name = pipe_name(); command += launch_arguments(name)
    switch = PointerSwitch(serial_log_path, PipeChannel(name), alive=lambda: vm.poll() is None); switch.start()
    if not switch.wait_connected(): ...          # QEMU waits for the client
    ...; switch.stop()
"""
from pathlib import Path
import json
import re
import secrets
import sys
import threading
import time

KERNEL_OPTION = 'nexus.pointer=switch'      # /proc/cmdline: Aurora shows its "click to capture the mouse" notice
LOCK_LINE = re.compile(rb'AURORA CONSTRAINT lock (on|off)|AURORA (READY)')
REASSERT = 0.5                              # seconds between two checks of QEMU's active mouse while a lock lasts
IDLE_CHECK = 2.0                            # ... and otherwise


def available():
    """Whether this host has the launcher's monitor channel (Windows named pipes)."""
    return sys.platform == 'win32'


def pipe_name(): return 'nexus-qmp-' + secrets.token_hex(16)


def launch_arguments(name):
    """What build.py adds to the desktop VM's command line for the pointer switch: QEMU's monitor on the named pipe
    \\\\.\\pipe\\<name> (no network socket) and the kernel option."""
    return ['-chardev', 'pipe,id=nexusqmp,path=' + name, '-mon', 'chardev=nexusqmp,mode=control', '-fw_cfg', 'name=opt/nexus/cmdline,string=' + KERNEL_OPTION]


class QmpTimeout(Exception): pass
class QmpRefused(Exception): pass           # an error reply


class PipeChannel:
    """The launcher's end of QEMU's monitor pipe. Reads never wait (PeekNamedPipe first): a synchronous handle
    serialises its operations, a pending read would hold up the next write."""
    def __init__(self, name): self.name, self.handle = name, None

    def open(self):
        """OSError while QEMU has not created the pipe yet, and for everyone but its first client."""
        import _winapi
        self.close()
        self.handle = _winapi.CreateFile('\\\\.\\pipe\\' + self.name, _winapi.GENERIC_READ | _winapi.GENERIC_WRITE, 0, _winapi.NULL, _winapi.OPEN_EXISTING, 0, _winapi.NULL)

    def send(self, data):
        import _winapi
        if self.handle is None: raise OSError('the monitor pipe is closed')
        while data: data = data[_winapi.WriteFile(self.handle, data)[0]:]

    def receive(self):
        """What has arrived (b'' when nothing has)."""
        import _winapi
        if self.handle is None: raise OSError('the monitor pipe is closed')
        available = _winapi.PeekNamedPipe(self.handle, 0)[0]
        return _winapi.ReadFile(self.handle, available)[0] if available else b''

    def close(self):
        import _winapi
        handle, self.handle = self.handle, None
        if handle is not None:
            try: _winapi.CloseHandle(handle)
            except OSError: pass


class Qmp:
    """QMP on an open channel (open/send/receive/close as PipeChannel). Every line QEMU sends is read as it comes.
    One command at a time, and nothing but the command: no byte is sent while QEMU owes an answer (see the module
    text) - a command whose answer is late is waited for, never sent again."""
    def __init__(self, channel, keep_going=lambda: True):
        self.channel, self.keep_going = channel, keep_going; self.buffer = b''; self.serial = 0; self.greeted = self.negotiated = False
        self.waiting = None                 # the id of the command QEMU has not answered yet

    def message(self):
        """The next complete line that has arrived, parsed (None: none has); a line that is not a JSON object is skipped."""
        while True:
            line, newline, rest = self.buffer.partition(b'\n')
            if not newline:
                data = self.channel.receive()
                if not data: return None
                self.buffer = (self.buffer + data)[-(1 << 20):]
                continue
            self.buffer = rest
            try: message = json.loads(line)
            except ValueError: continue
            if isinstance(message, dict): return message

    def wait(self, wanted, timeout):
        deadline = time.monotonic() + timeout
        while True:
            message = self.message()
            if message is None:
                if time.monotonic() > deadline or not self.keep_going(): raise QmpTimeout('no answer from QEMU within %.1f s' % timeout)
                time.sleep(0.004)
            elif wanted(message): return message

    def drain(self):
        while self.message() is not None: pass

    def answer(self, timeout):
        """The answer to the command QEMU has (QmpTimeout: not yet)."""
        serial = self.waiting
        reply = self.wait(lambda m: m.get('id') == serial and ('return' in m or 'error' in m), timeout)
        self.waiting = None; return reply

    def cmd(self, name, arguments=None, timeout=5.0):
        if self.waiting is not None: self.answer(timeout)                         # QmpTimeout: still nothing new is sent
        self.serial += 1; request = {'execute': name, 'id': self.serial}
        if arguments is not None: request['arguments'] = arguments
        self.channel.send(json.dumps(request).encode()); self.waiting = self.serial        # the object alone: no newline after it
        reply = self.answer(timeout)
        if 'error' in reply: raise QmpRefused(json.dumps(reply['error']))
        return reply['return']

    def ready(self, timeout=3.0):
        """The greeting and the capabilities negotiation, once (a greeting that was missed does not matter: QEMU
        answers qmp_capabilities either way, and says so when the negotiation is already over)."""
        if self.negotiated: return
        if not self.greeted:
            try: self.wait(lambda m: 'QMP' in m, timeout)
            except QmpTimeout: pass
            self.greeted = True
        try: self.cmd('qmp_capabilities', timeout=timeout)
        except QmpRefused as error:
            if 'already' not in str(error): raise
        self.negotiated = True


def choose(mice, relative):
    """The query-mice entry to activate: the PS/2 mouse (else any relative device) or the tablet (else any absolute one)."""
    wanted = [m for m in mice if bool(m.get('absolute')) != relative]
    if not wanted: return None
    for m in wanted:
        if ('PS/2' in m.get('name', '')) if relative else ('Tablet' in m.get('name', '')): return m
    return wanted[0]


class PointerSwitch(threading.Thread):
    """Follows `serial` (the VM's serial log file) and keeps QEMU's active mouse relative while Aurora has a pointer lock.

    channel: the VM's monitor (PipeChannel; opened and closed by the thread); `alive` says whether the VM still runs.
    events: [(seconds since start, text)] - every switch and every new error, for the log and the tests;
    switches / errors / opens / polls (answered query-mice): counters; error: the last error's text; released: stop() left the tablet active."""
    def __init__(self, serial, channel, alive=lambda: True, log=None):
        super().__init__(daemon=True, name='nexus-pointer-switch')
        self.serial, self.channel, self.alive, self.log = Path(serial), channel, alive, log
        self.locked = False; self.events = []; self.started = time.time(); self.switches = self.errors = self.opens = self.polls = 0; self.error = None; self.released = False
        self.connected = threading.Event()          # the channel was opened (QEMU starts the machine after that)
        self._halt = threading.Event(); self._qmp = None; self._offset = 0; self._tail = b''
        self._stale = self._signature()             # the log of the session before: QEMU truncates it when it gets to its serial port

    def note(self, text):
        self.events.append((round(time.time() - self.started, 3), text))
        if self.log: self.log('[pointer] ' + text)

    def _signature(self):
        try: status = self.serial.stat(); return (status.st_size, status.st_mtime_ns)
        except OSError: return None

    def scan(self):
        """New complete lines of the serial log -> self.locked. Returns whether it changed."""
        if self._stale is not None:
            if self._signature() == self._stale: return False
            self._stale = None
        try:
            with self.serial.open('rb') as f:
                f.seek(0, 2); size = f.tell()
                if size < self._offset: self._offset = 0; self._tail = b''; self.locked = False     # a new log (the VM was started again)
                f.seek(self._offset); data = f.read(); self._offset += len(data)
        except OSError: return False
        if not data: return False
        text = self._tail + data; cut = text.rfind(b'\n') + 1; self._tail = text[cut:][-200:]; before = self.locked
        for m in LOCK_LINE.finditer(text[:cut]): self.locked = m.group(1) == b'on'
        return self.locked != before

    def apply(self):
        """Makes QEMU's active mouse what self.locked asks for. Returns whether it had to switch."""
        self._qmp.ready()
        mice = self._qmp.cmd('query-mice') or []; self.polls += 1
        relative = choose(mice, True); absolute = choose(mice, False)
        if not relative or not absolute: return False                             # one kind of pointer only: nothing to switch
        want = relative if self.locked else absolute
        if want.get('current'): return False
        self._qmp.cmd('human-monitor-command', {'command-line': 'mouse_set %d' % want['index']})
        self.switches += 1; self.note('%s -> %s (mouse_set %d)' % ('pointer lock' if self.locked else 'no pointer lock', want.get('name'), want['index']))
        return True

    def _failed(self, error):
        """Notes the error and goes on: on the same connection, or - when the channel itself broke - without one
        (the loop opens it again)."""
        if not self.alive(): return                                               # the VM ended: its monitor went with it
        self.errors += 1; text = '%s: %s' % (type(error).__name__, error)
        if text != self.error or self.errors % 500 == 0: self.note('error: ' + text[:300])
        self.error = text
        if isinstance(error, (OSError, EOFError)) and self._qmp is not None: self._drop(); self.note('the monitor channel broke: opening it again')

    def _attempt(self, action):
        try: return action()
        except Exception as error:      # noqa: BLE001 - nothing ends this thread while the VM runs
            self._failed(error); return None

    def _open(self):
        try: self.channel.open()
        except Exception as error:      # noqa: BLE001
            if self.connected.is_set(): self._failed(error)                       # before the first connection: QEMU is still starting
            return False
        self._qmp = Qmp(self.channel, keep_going=self.alive); self.opens += 1; self.connected.set()
        if self.opens > 1: self.note('the monitor channel is open again')
        return True

    def _drop(self):
        self._qmp = None
        try: self.channel.close()
        except Exception: pass          # noqa: BLE001

    def _release(self):
        """stop() while the VM runs: the tablet is QEMU's active mouse when the launcher lets go."""
        self.locked = False; deadline = time.monotonic() + 3
        while time.monotonic() < deadline and self.alive():
            if self._qmp is not None or self._open():
                try: self.apply(); self.released = True; return
                except Exception as error: self._failed(error)                    # noqa: BLE001
            time.sleep(0.1)

    def run(self):
        try:
            last = retry = 0.0; pause = 0.05
            while self.alive() and not self._halt.is_set():
                now = time.monotonic()
                if self._qmp is None:
                    if now >= retry:
                        if self._open(): pause = 0.05
                        else: retry = time.monotonic() + pause; pause = min(pause * 1.5, 2.0) if self.connected.is_set() else 0.05
                else:
                    changed = self._attempt(self.scan)
                    if changed or now - last >= (REASSERT if self.locked else IDLE_CHECK): self._attempt(self.apply); last = time.monotonic()
                    elif self._qmp is not None: self._attempt(self._qmp.drain)
                self._halt.wait(0.05)
            if self._halt.is_set() and self.alive(): self._release()
        finally:
            self._drop()                # never an open pipe nobody reads: see the module text

    def wait_connected(self, timeout=30.0):
        """Whether the channel was opened within `timeout` (False at once when the VM or the thread ended)."""
        deadline = time.monotonic() + timeout
        while not self.connected.wait(0.05):
            if time.monotonic() > deadline or not self.alive() or not self.is_alive(): return False
        return True

    def stop(self):
        self._halt.set()
        if self.is_alive(): self.join(8)
