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

Pointer motion at the monitor's rate. QEMU 9.1's window looks for host input every 10 ms (30 ms after a pause), so a
window dragged on a 240 Hz monitor moved in 100 steps a second. PointerMotion reads the host's pointer at the monitor's
rate while it is over the VM's window and hands every new position to the tablet (QMP input-send-event); buttons, wheel
and keys stay with the window. That needs a channel QEMU answers at once, and the pipe is not one (it is looked at when
the main loop happens to turn: up to 30 ms): MotionChannel is a second monitor on a local (AF_UNIX) socket in a new
directory of the user's temporary folder, which other users cannot enter and a web page cannot reach. It is an extra:
without it - the socket cannot be made, an error, a lock of the pointer - the window's own input is all there is, as
before.

    name = pipe_name(); command += launch_arguments(name)
    switch = PointerSwitch(serial_log_path, PipeChannel(name), alive=lambda: vm.poll() is None); switch.start()
    if not switch.wait_connected(): ...          # QEMU waits for the client
    ...; switch.stop()
"""
from pathlib import Path
import json
import os
import re
import secrets
import shutil
import socket
import sys
import tempfile
import threading
import time

KERNEL_OPTION = 'nexus.pointer=switch'      # /proc/cmdline: Aurora shows its "click to capture the mouse" notice
LAYOUT_LINE = re.compile(rb'AURORA LAYOUT \S+ on (\d+)x(\d+)@')
LOCK_LINE = re.compile(rb'AURORA CONSTRAINT lock (on|off)|AURORA (READY)')
REASSERT = 0.5                              # seconds between two checks of QEMU's active mouse while a lock lasts
IDLE_CHECK = 2.0                            # ... and otherwise


def available():
    """Whether this host has the launcher's monitor channel (Windows named pipes)."""
    return sys.platform == 'win32'


def pipe_name(): return 'nexus-qmp-' + secrets.token_hex(16)


def monitor_refresh():
    """The refresh rate (Hz) of the monitor the VM's window opens on, the primary one; 0 when Windows does not say.
    NEXUS_REFRESH=N in the environment decides instead (60: the fixed rate of before)."""
    try: wanted = int(os.environ.get('NEXUS_REFRESH', ''))
    except ValueError: wanted = 0
    if wanted: return wanted if 24 <= wanted <= 500 else 0
    if sys.platform != 'win32': return 0
    try:
        import ctypes
        mode = (ctypes.c_ubyte * 220)()                                             # DEVMODEW: dmSize at 68, dmDisplayFrequency at 184
        ctypes.c_uint16.from_buffer(mode, 68).value = 220
        if not ctypes.windll.user32.EnumDisplaySettingsW(None, -1, ctypes.byref(mode)): return 0      # ENUM_CURRENT_SETTINGS
        rate = ctypes.c_uint32.from_buffer(mode, 184).value
    except (OSError, AttributeError, ValueError): return 0
    if rate + 1 in (24, 30, 60, 72, 120, 144, 240, 360): rate += 1                  # 59.94, 119.88, 239.76 Hz are reported rounded down
    return rate if 24 <= rate <= 500 else 0


# Windows' names of the time zones (without their usual ending " Standard Time") and the tz database's (CLDR windowsZones)
WINDOWS_ZONES = '''Dateline=Etc/GMT+12|UTC-11=Etc/GMT+11|Aleutian=America/Adak|Hawaiian=Pacific/Honolulu|Marquesas=Pacific/Marquesas|Alaskan=America/Anchorage|UTC-09=Etc/GMT+9
Pacific=America/Los_Angeles|Pacific Standard Time (Mexico)=America/Tijuana|UTC-08=Etc/GMT+8|US Mountain=America/Phoenix|Mountain=America/Denver|Mountain Standard Time (Mexico)=America/Mazatlan
Yukon=America/Whitehorse|Central America=America/Guatemala|Central=America/Chicago|Easter Island=Pacific/Easter|Central Standard Time (Mexico)=America/Mexico_City|Canada Central=America/Regina
SA Pacific=America/Bogota|Eastern Standard Time (Mexico)=America/Cancun|Eastern=America/New_York|Haiti=America/Port-au-Prince|Cuba=America/Havana|US Eastern=America/Indiana/Indianapolis
Turks And Caicos=America/Grand_Turk|Paraguay=America/Asuncion|Atlantic=America/Halifax|Venezuela=America/Caracas|Central Brazilian=America/Cuiaba|SA Western=America/La_Paz|Pacific SA=America/Santiago
Newfoundland=America/St_Johns|Tocantins=America/Araguaina|E. South America=America/Sao_Paulo|SA Eastern=America/Cayenne|Argentina=America/Argentina/Buenos_Aires|Greenland=America/Nuuk
Montevideo=America/Montevideo|Magallanes=America/Punta_Arenas|Saint Pierre=America/Miquelon|Bahia=America/Bahia|UTC-02=Etc/GMT+2|Azores=Atlantic/Azores|Cape Verde=Atlantic/Cape_Verde
GMT=Europe/London|Greenwich=Atlantic/Reykjavik|Sao Tome=Africa/Sao_Tome|Morocco=Africa/Casablanca|W. Europe=Europe/Berlin|Central Europe=Europe/Budapest|Romance=Europe/Paris
Central European=Europe/Warsaw|W. Central Africa=Africa/Lagos|Jordan=Asia/Amman|GTB=Europe/Bucharest|Middle East=Asia/Beirut|Egypt=Africa/Cairo|E. Europe=Europe/Chisinau|Syria=Asia/Damascus
West Bank=Asia/Hebron|South Africa=Africa/Johannesburg|FLE=Europe/Kiev|Israel=Asia/Jerusalem|South Sudan=Africa/Juba|Kaliningrad=Europe/Kaliningrad|Sudan=Africa/Khartoum|Libya=Africa/Tripoli
Namibia=Africa/Windhoek|Arabic=Asia/Baghdad|Turkey=Europe/Istanbul|Arab=Asia/Riyadh|Belarus=Europe/Minsk|Russian=Europe/Moscow|E. Africa=Africa/Nairobi|Iran=Asia/Tehran|Arabian=Asia/Dubai
Astrakhan=Europe/Astrakhan|Azerbaijan=Asia/Baku|Russia Time Zone 3=Europe/Samara|Mauritius=Indian/Mauritius|Saratov=Europe/Saratov|Georgian=Asia/Tbilisi|Volgograd=Europe/Volgograd
Caucasus=Asia/Yerevan|Afghanistan=Asia/Kabul|West Asia=Asia/Tashkent|Ekaterinburg=Asia/Yekaterinburg|Pakistan=Asia/Karachi|Qyzylorda=Asia/Qyzylorda|India=Asia/Kolkata|Sri Lanka=Asia/Colombo
Nepal=Asia/Kathmandu|Central Asia=Asia/Bishkek|Bangladesh=Asia/Dhaka|Omsk=Asia/Omsk|Myanmar=Asia/Yangon|SE Asia=Asia/Bangkok|Altai=Asia/Barnaul|W. Mongolia=Asia/Hovd|North Asia=Asia/Krasnoyarsk
N. Central Asia=Asia/Novosibirsk|Tomsk=Asia/Tomsk|China=Asia/Shanghai|North Asia East=Asia/Irkutsk|Singapore=Asia/Singapore|W. Australia=Australia/Perth|Taipei=Asia/Taipei
Ulaanbaatar=Asia/Ulaanbaatar|Aus Central W.=Australia/Eucla|Transbaikal=Asia/Chita|Tokyo=Asia/Tokyo|North Korea=Asia/Pyongyang|Korea=Asia/Seoul|Yakutsk=Asia/Yakutsk
Cen. Australia=Australia/Adelaide|AUS Central=Australia/Darwin|E. Australia=Australia/Brisbane|AUS Eastern=Australia/Sydney|West Pacific=Pacific/Port_Moresby|Tasmania=Australia/Hobart
Vladivostok=Asia/Vladivostok|Lord Howe=Australia/Lord_Howe|Bougainville=Pacific/Bougainville|Russia Time Zone 10=Asia/Srednekolymsk|Magadan=Asia/Magadan|Norfolk=Pacific/Norfolk
Sakhalin=Asia/Sakhalin|Central Pacific=Pacific/Guadalcanal|Russia Time Zone 11=Asia/Kamchatka|New Zealand=Pacific/Auckland|UTC+12=Etc/GMT-12|Fiji=Pacific/Fiji|Chatham Islands=Pacific/Chatham
British Columbia=America/Vancouver|Alberta=America/Edmonton|Manitoba=America/Winnipeg|Mid-Atlantic=Etc/GMT+2|Kamchatka=Asia/Kamchatka
UTC+13=Etc/GMT-13|Tonga=Pacific/Tongatapu|Samoa=Pacific/Apia|Line Islands=Pacific/Kiritimati'''


def time_zone():
    """The tz database's name of this PC's time zone ('Asia/Kolkata'), '' when it is UTC or not known.
    NEXUS_TIMEZONE=NAME in the environment decides instead."""
    zone = os.environ.get('NEXUS_TIMEZONE', '')
    if not zone and sys.platform == 'win32':
        try:
            import winreg
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r'SYSTEM\CurrentControlSet\Control\TimeZoneInformation') as key:
                name = str(winreg.QueryValueEx(key, 'TimeZoneKeyName')[0]).split('\0')[0]
        except OSError: return ''
        names = dict(entry.split('=') for entry in WINDOWS_ZONES.replace('\n', '|').split('|'))
        zone = names.get(name) or names.get(name.removesuffix(' Standard Time'), '')
    return zone if re.fullmatch(r'[A-Za-z]+(/[A-Za-z0-9_+-]+){1,2}', zone) else ''


def kernel_options():
    """The kernel options of a desktop VM in QEMU's window: the pointer switch, the window's mouse cursor as the
    guest's (nexus.cursor=host: it moves at the monitor's rate), the monitor's refresh rate and the PC's time zone
    (nexus.timezone: nexusd takes it while the system's own is still the installer's UTC)."""
    rate, zone = monitor_refresh(), time_zone()
    return ' '.join([KERNEL_OPTION, 'nexus.cursor=host', *(['nexus.refresh=%d' % rate] if rate else []), *(['nexus.timezone=' + zone] if zone else [])])


def launch_arguments(name):
    """What build.py adds to the desktop VM's command line for the pointer switch: QEMU's monitor on the named pipe
    \\\\.\\pipe\\<name> (no network socket) and the kernel options."""
    return ['-chardev', 'pipe,id=nexusqmp,path=' + name, '-mon', 'chardev=nexusqmp,mode=control', '-fw_cfg', 'name=opt/nexus/cmdline,string=' + kernel_options()]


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
                getattr(self.channel, 'idle', time.sleep)(0.004)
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
        self.layouts = []                           # (width, height) of every display Aurora lit up, as last printed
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
        sizes = [(int(m.group(1)), int(m.group(2))) for m in LAYOUT_LINE.finditer(text[:cut])]
        if sizes: self.layouts = sizes[-1:]                                         # the launcher's machine has one display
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


class MotionChannel:
    """The launcher's end of the motion monitor: a local socket (AF_UNIX, which Python's socket module does not offer on
    Windows: made with Winsock, then used as any socket). path: at most 107 bytes. close() removes the directory."""
    def __init__(self):
        self.directory = tempfile.mkdtemp(prefix='nexus-'); self.path = os.path.join(self.directory, 'motion'); self.socket = None

    def arguments(self):
        """QEMU's side ([] when the path is too long or has a character QEMU's option syntax gives a meaning)."""
        if len(os.fsencode(self.path)) > 107 or ',' in self.path or not self.path.isascii(): return []
        return ['-chardev', 'socket,id=nexusmotion,path=' + self.path + ',server=on,wait=off', '-mon', 'chardev=nexusmotion,mode=control']

    def open(self):
        import ctypes
        if self.socket is not None: self.socket.close(); self.socket = None
        socket.socket().close()                                                     # Winsock is started
        winsock = ctypes.WinDLL('ws2_32', use_last_error=True); winsock.socket.restype = ctypes.c_size_t
        handle = winsock.socket(1, 1, 0)                                            # AF_UNIX, SOCK_STREAM
        if handle == ctypes.c_size_t(-1).value: raise OSError('no local sockets (%d)' % winsock.WSAGetLastError())
        address = ((1).to_bytes(2, 'little') + os.fsencode(self.path)).ljust(110, b'\0')
        if winsock.connect(ctypes.c_size_t(handle), address, len(address)):
            error = winsock.WSAGetLastError(); winsock.closesocket(ctypes.c_size_t(handle)); raise OSError('motion socket: %d' % error)
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_STREAM, 0, fileno=handle); self.socket.settimeout(1.0)

    def send(self, data):
        if self.socket is None: raise OSError('the motion socket is closed')
        self.socket.sendall(data)

    def receive(self):
        if self.socket is None: raise OSError('the motion socket is closed')
        if not self._readable(0): return b''
        data = self.socket.recv(65536)
        if not data: raise EOFError('QEMU closed the motion socket')
        return data

    def _readable(self, seconds):
        import select
        return bool(select.select([self.socket], [], [], seconds)[0])

    def idle(self, seconds): self._readable(seconds)                                # Qmp.wait: until something arrives

    def close(self):
        if self.socket is not None:
            try: self.socket.close()
            except OSError: pass
            self.socket = None
        shutil.rmtree(self.directory, ignore_errors=True)


def surface_position(x, y, width, height, surface):
    """Client-area point x,y of a window of width x height -> pixel of the guest's picture, which SDL shows as large as
    fits, centred (None: beside it)."""
    if width <= 0 or height <= 0: return None
    scale = min(width / surface[0], height / surface[1])
    px = int((x - (width - surface[0] * scale) / 2) // scale); py = int((y - (height - surface[1] * scale) / 2) // scale)
    return (px, py) if 0 <= px < surface[0] and 0 <= py < surface[1] else None


class HostPointer:
    """Where the host's pointer is in the VM's window, in pixels of the guest's picture."""
    def __init__(self, pid):
        import ctypes
        from ctypes import wintypes
        self.pid, self.ctypes, self.wintypes = pid, ctypes, wintypes; user32 = self.user32 = ctypes.WinDLL('user32')
        user32.WindowFromPoint.argtypes = [wintypes.POINT]; user32.WindowFromPoint.restype = wintypes.HWND
        user32.ScreenToClient.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.POINT)]; user32.GetClientRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
        user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
        try:   # one coordinate system whatever the windows' DPI awareness: physical pixels (per monitor, version 2; of this thread)
            user32.SetThreadDpiAwarenessContext.argtypes = [ctypes.c_void_p]; user32.SetThreadDpiAwarenessContext(ctypes.c_void_p(-4))
        except AttributeError: pass

    def position(self, surface):
        point = self.wintypes.POINT()
        if not self.user32.GetCursorPos(self.ctypes.byref(point)): return None       # the secure desktop (lock screen, UAC)
        window = self.user32.WindowFromPoint(point); owner = self.wintypes.DWORD()
        if not window: return None
        self.user32.GetWindowThreadProcessId(window, self.ctypes.byref(owner))
        if owner.value != self.pid: return None
        area = self.wintypes.RECT()
        if not self.user32.ScreenToClient(window, self.ctypes.byref(point)) or not self.user32.GetClientRect(window, self.ctypes.byref(area)): return None
        return surface_position(point.x, point.y, area.right, area.bottom, surface)


class PointerMotion(threading.Thread):
    """Hands the host pointer's position to the guest's tablet `rate` times a second while it moves over the VM's window.

    surface(): the guest picture's (width, height), None while it is not known; paused(): a program has the pointer
    locked (the relative mouse is in charge). pointer: position(surface) as HostPointer. Ends by itself on any error."""
    def __init__(self, channel, rate, surface, paused, alive=lambda: True, pointer=None, log=None):
        super().__init__(daemon=True, name='nexus-pointer-motion')
        self.channel, self.rate, self.surface, self.paused, self.alive, self.make_pointer, self.log = channel, max(60, rate or 0), surface, paused, alive, pointer, log
        self.sent = 0; self.error = None; self._halt = threading.Event()

    def _connect(self):
        while self.alive() and not self._halt.is_set():
            try: self.channel.open(); return True
            except OSError as error: self.error = str(error)                         # QEMU has not made the socket yet
            if self._halt.wait(0.2): break
        return False

    def run(self):
        try:
            pointer = self.make_pointer()
            if not self._connect(): return
            self.error = None; qmp = Qmp(self.channel, keep_going=self.alive); qmp.ready()
            step = 1.0 / self.rate; last = None; moved = 0.0; due = time.perf_counter()
            while self.alive() and not self._halt.is_set():
                surface = self.surface(); now = time.perf_counter()
                place = pointer.position(surface) if surface and not self.paused() else None
                if place is not None and place != last:
                    # the value QEMU's own window computes for this pixel: both sources agree
                    qmp.cmd('input-send-event', {'events': [{'type': 'abs', 'data': {'axis': axis, 'value': value * 0x7fff // size}}
                                                            for axis, value, size in (('x', place[0], surface[0]), ('y', place[1], surface[1]))]})
                    self.sent += 1; moved = now
                last = place
                qmp.drain()                                                          # QEMU's events: read as they come
                due += step if now - moved < 1.0 else 0.012                          # a resting pointer is looked at less often
                now = time.perf_counter()
                if due > now: time.sleep(due - now)
                else: due = now
        except Exception as error:      # noqa: BLE001 - the window's own input goes on
            if not self._halt.wait(0.3) and self.alive():                            # not just QEMU ending: its socket closes a moment before the process is gone
                self.error = '%s: %s' % (type(error).__name__, error)
                if self.log: self.log('[motion] ended: ' + self.error[:300])
        finally: self.channel.close()

    def stop(self):
        self._halt.set()
        if self.is_alive(): self.join(8)
        else: self.channel.close()
