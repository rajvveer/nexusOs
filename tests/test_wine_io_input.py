"""Windows games on NexusOS: mouse and keyboard of a Windows program (tests/wine/wiinput.c, a plain GDI window) under Wine.

    python -I tests/test_wine_io_input.py WORK --disk PREPARED.img [--bits 64,32] [--pointer switch|tablet|ps2] [--smp 2]
           [--accel auto|whpx|tcg] [--qmp-port 4962] [--http-port 9362] [--baseline] [--no-launcher]

The program reads commands from a file the guest script writes; each phase's counters are printed when the next one
starts, and this test injects input through QMP in between, the way QEMU's window routes it: absolute reports reach the
tablet, relative ones the PS/2 mouse, keys the USB keyboard. The launcher's pointer switch (arch/x86_64/launcher_input.py)
runs against the test VM exactly as build.py runs it: its named-pipe monitor (launch_arguments), the serial log; while
the first program holds its lock the channel goes wrong on purpose (a late answer, lines that are not QMP).
  free      pointer to client positions (WM_MOUSEMOVE coordinates), left/right/middle clicks, wheel, typed keys
  look      mouselook: hidden cursor + ClipCursor + SetCursorPos(centre); 3000 px to the right (more than the screen is
            wide), down, back: the summed deltas equal what was sent; click, wheel and the side buttons while locked;
            Aurora locks the pointer and the launcher makes QEMU's active mouse the relative one for as long
  raw       raw input (WM_INPUT), with and without RIDEV_NOLEGACY; hidden cursor without ClipCursor (the lock comes from
            the raw-input registration)
  dimouse   DirectInput8 exclusive mouse, buffered data
  recentre  hidden cursor + SetCursorPos(centre) without ClipCursor (older games, windowed)
  unlock    the cursor is shown again and follows the pointer; QEMU's active mouse is the tablet again
  keys      eight keys held at once (window messages, GetAsyncKeyState, DirectInput, raw input), function and control
            keys; a pointer-locked program gets Aurora's own shortcut keys (F4, Ctrl+Space, Super); a held key stays down
  fullkeys  a borderless screen-sized (fullscreen) window of the Windows program without a pointer lock gets Aurora's
            keys too, Alt+F4 included (the program takes it itself)
  native    a fullscreen window of a native Wayland program (arch/x86_64/gameio_fswin_user.c) does not: F4 opens
            Launchpad, Ctrl+Space Spotlight, Super Launchpad, Alt+F4 closes the window (Aurora's xdg_toplevel.close)
  focus     Alt+Tab away from a locked program: the lock ends, the other window is active; a key released meanwhile is
            not stuck; Alt+Tab back locks again and mouselook continues
  desktop   Super+D (Aurora keeps every Super+key combination) shows the desktop: the lock ends; back with a click
  exit      the program dies while it holds the pointer: the lock ends and Aurora's cursor is back
Result: WORK/result.json, screenshots, serial.log."""
from pathlib import Path
import argparse
import json
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import aurora_vm  # noqa: E402
import wine_host  # noqa: E402
import wine_io_vm as io  # noqa: E402

ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path); ap.add_argument('--disk', type=Path, required=True)
ap.add_argument('--bits', default='64,32'); ap.add_argument('--pointer', default='switch', choices=('switch', 'tablet', 'ps2'))
ap.add_argument('--smp', type=int, default=2); ap.add_argument('--memory', type=int, default=2048)
ap.add_argument('--accel', default='auto', choices=('auto', 'whpx', 'tcg', 'whpx-apic'))
ap.add_argument('--qmp-port', type=int, default=4962); ap.add_argument('--http-port', type=int, default=9362); ap.add_argument('--tcp-port', type=int, default=9363)
ap.add_argument('--winedebug', default='err+all,fixme-all'); ap.add_argument('--baseline', action='store_true')
ap.add_argument('--disk-build', action='store_true', help='run the Aurora and Wine driver the disk has (baseline) instead of staging the build of this tree')
ap.add_argument('--phases', default='', help='only these phases (names), after "free"')
ap.add_argument('--no-launcher', action='store_true', help='do not run the launcher\'s pointer switch against the VM')
args = ap.parse_args()
args.winedebug = args.winedebug.replace('/', ',')   # cmd.exe splits batch arguments at commas: err+all/fixme-all works too
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
BITS = [int(b) for b in args.bits.replace('+', ',').split(',')]; ONLY = set(args.phases.replace('+', ',').split(',')) if args.phases else None   # '+' works as the list separator too: cmd.exe splits batch arguments at commas
NATIVE = not ONLY or 'native' in ONLY
CMD = '/home/nexus/wi/cmd.txt'
started = time.time(); checks = []
result = {'test': 'wine_io_input', 'passed': False, 'bits': BITS, 'pointer': args.pointer, 'checks': checks, 'reports': {}}


def check(suite, name, ok, detail=''):
    checks.append({'suite': suite, 'check': name, 'ok': bool(ok), 'detail': str(detail)[:900]})
    print('%s %-8s %s%s' % ('PASS' if ok else 'FAIL', suite, name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)
    return bool(ok)


def near(value, wanted, tolerance=1):
    try: return all(abs(int(a) - b) <= tolerance for a, b in zip(str(value).split(','), wanted))
    except ValueError: return False


FULL = [(1, 'free', 'keylog'), (2, 'look', 'hide clip look'), (3, 'raw', 'hide clip raw'), (4, 'rawonly', 'hide rawonly'), (5, 'dimouse', 'hide clip dimouse'),
        (6, 'recentre', 'hide look'), (7, 'unlock', 'keylog'), (8, 'keys', 'keylog dikbd'), (13, 'rawkeys', 'keylog rawkbd'), (14, 'fullkeys', 'full keylog keepopen'), (9, 'gamekeys', 'hide clip look keylog'),
        (10, 'focus', 'hide clip look'), (11, 'desktop', 'hide clip look keylog'), (12, 'exit', 'hide clip look')]
SHORT = [(1, 'free', 'keylog'), (2, 'look', 'hide clip look'), (3, 'raw', 'hide clip raw'), (5, 'dimouse', 'hide clip dimouse'), (6, 'recentre', 'hide look'),
         (8, 'keys', 'keylog dikbd'), (13, 'rawkeys', 'keylog rawkbd'), (7, 'unlock', 'keylog')]
def phases(bits):
    table = FULL if bits == BITS[0] else SHORT
    return [p for p in table if not ONLY or p[1] in ONLY or p[1] == 'free']


def guest_script():
    s = io.Script(args.http_port, args.winedebug); s.prefix()
    s.mark('PHASE input'); s.bg('other', io.WINE, 'notepad'); s.gate('other')
    for bits in BITS:
        s.cmd('rm', CMD); s.bg('in%d' % bits, io.WINE, '/home/nexus/wi/wiinput%d.exe' % bits); s.gate('ready%d' % bits)
        for serial, name, words in phases(bits):
            s.cmd('write', CMD, '%d %s' % (serial, words)); s.gate('p%d_%d' % (serial, bits))
        s.cmd('write', CMD, '98 die' if bits == BITS[0] else '99 quit'); s.gate('end%d' % bits); s.wait('in%d' % bits, 60)
    s.cmd('kill', 'other'); s.wait('other', 30)
    if NATIVE: s.mark('PHASE native'); s.bg('fswin', '/home/nexus/wi/gameio-fswin'); s.gate('native'); s.wait('fswin', 60)
    s.finish(); return s.text()


class Run:
    def __init__(self, vm, c, switcher): self.vm, self.c, self.switcher = vm, c, switcher; self.bits = 0; self.origin = (0, 0); self.window = None; self.begin = 0; self.state = {}

    def client(self, x, y): return self.origin[0] + x, self.origin[1] + y
    def tag(self, text): return '%s (%d-bit)' % (text, self.bits)

    def report(self, serial, seconds=20):
        """The counters of phase `serial` of this program (printed when the next phase starts)."""
        m = self.c.wait(r'WI INFO input: report serial=%d ([^\r\n]*)' % serial, seconds, after=self.begin)
        if not m: return None
        values = {}
        for key, value in re.findall(r'(\w+)=(\S+)', m.group(1)):
            try: values[key] = int(value)
            except ValueError: values[key] = value
        result['reports']['%d/%d' % (self.bits, serial)] = m.group(1); return values

    def phase_start(self, serial, seconds=30):
        """Offset in the log where phase `serial` of this program began, or None."""
        m = self.c.wait(r'WI INFO input: phase serial=%d [^\r\n]*' % serial, seconds, after=self.begin)
        return self.begin + m.start() if m else None

    def lock_lines(self, after): return re.findall(r'AURORA CONSTRAINT lock (on|off)', self.c.log()[after:])

    def wait_lock(self, state, after, seconds=8):
        end = time.time() + seconds
        while time.time() < end:
            if self.lock_lines(after)[-1:] == [state]: return True
            time.sleep(0.1)
        return False

    def settle_lock(self, quiet=0.7, seconds=6):
        """Wait until Aurora printed no pointer-lock line for `quiet` seconds (Wine applies its clip several times when a window is activated)."""
        end = time.time() + seconds; count = len(self.lock_lines(self.begin)); since = time.time()
        while time.time() < end and time.time() - since < quiet:
            time.sleep(0.1); now = len(self.lock_lines(self.begin))
            if now != count: count = now; since = time.time()
        return self.lock_lines(self.begin)[-1:]

    def mouse_mode(self):
        for m in self.vm.mice():
            if m.get('current'): return m['name'], bool(m['absolute'])
        return None, None

    def wait_mouse(self, absolute, seconds=5):
        end = time.time() + seconds
        while time.time() < end:
            if self.mouse_mode()[1] == absolute: return True
            time.sleep(0.1)
        return False

    def look_motion(self):
        """Relative motion of a mouselook test: 3000 px right, 600 down, then back by (1000, 400): net (+2000, +200)."""
        for _ in range(60): self.vm.rel(50, 0); time.sleep(0.012)
        for _ in range(30): self.vm.rel(0, 20); time.sleep(0.012)
        for _ in range(40): self.vm.rel(-25, -10); time.sleep(0.012)
        time.sleep(0.6)


# ---------------------------------------------------------------- what is done in a phase, and what its report must say
def do_free(r, start):
    vm = r.vm
    vm.move_to(*r.client(100, 50)); time.sleep(0.3); vm.move_to(*r.client(500, 400)); time.sleep(0.3)
    for name in ('left', 'right', 'middle'): vm.click(name)
    vm.wheel(3); time.sleep(0.3)
    for key in 'wasd': vm.tap(key)
    time.sleep(0.5)


def see_free(r, v, start):
    check('free', r.tag('WM_MOUSEMOVE has the client position the pointer was moved to (500,400: got %s)' % v.get('last')), near(v.get('last'), (500, 400)), v)
    check('free', r.tag('left, right and middle clicks (down/up %s %s %s)' % (v.get('L'), v.get('R'), v.get('M'))), v.get('L') == '1/1' and v.get('R') == '1/1' and v.get('M') == '1/1', v)
    check('free', r.tag('three wheel clicks away from the user give WM_MOUSEWHEEL +360 (%s)' % v.get('wheel')), v.get('wheel') == 360, v)
    keys = [k for k in r.c.all(r'WI INFO input: key (down|up) vk=0x(\w+)', after=start) if k[1] in ('57', '41', '53', '44')]
    check('free', r.tag('W A S D taps arrive as WM_KEYDOWN/WM_KEYUP in order'), keys[:8] == [(d, '%02x' % ord(k)) for k in 'WASD' for d in ('down', 'up')], keys[:12])
    check('free', r.tag('the cursor is shown'), v.get('showing') == 1, v)


def do_locked(suite, what, buttons=True, switch=True):
    def action(r, start):
        locked = r.wait_lock('on', r.begin, 8)
        check(suite, r.tag('%s: Aurora locks the pointer (zwp_locked_pointer_v1)' % what), locked, r.c.all(r'AURORA CONSTRAINT[^\r\n]*', after=start)[-4:])
        if switch and r.switcher:
            check(suite, r.tag('%s: the launcher makes QEMU\'s active mouse the relative one while the lock lasts' % what), r.wait_mouse(False), r.vm.mice())
        r.look_motion()
        if buttons:
            r.vm.click('left'); r.vm.click('side'); r.vm.click('extra'); r.vm.wheel(-2); time.sleep(0.4)
        if suite == 'look' and switch and r.switcher and r.bits == BITS[0]: switch_faults(r)
    return action


def switch_faults(r):
    """While a program holds the lock, things go wrong on the launcher's one monitor connection."""
    s, f = r.switcher, r.faulty; errors = s.errors; f.stall(6.5); f.garbage(3); end = time.time() + 9
    while time.time() < end and s.errors == errors: time.sleep(0.1)
    r.vm.hmp('mouse_set %d' % next(m['index'] for m in r.vm.mice() if m['absolute']))
    check('switch', r.tag('while the lock lasts the launcher\'s switch gets an answer 6.5 s late and lines that are not QMP: noted; QEMU\'s active mouse, set to the tablet behind its back, is the relative one again; same connection'),
          s.errors > errors and r.wait_mouse(False, 10) and f.opened == 1 and s.is_alive(), (s.events[-4:], r.vm.mice()))
    fault_errors[0] = s.errors


def see_motion(suite, what, field_x, field_y, extra=None):
    def verify(r, v, start):
        dx, dy = v.get(field_x), v.get(field_y)
        check(suite, r.tag('%s: the summed motion is what was sent (+2000,+200 after 3000 px to the right; got %s,%s)' % (what, dx, dy)), dx == 2000 and dy == 200, v)
        if extra: extra(r, v, start)
    return verify


def look_extra(r, v, start):
    check('look', r.tag('a click and the wheel while locked (left %s, wheel %s)' % (v.get('L'), v.get('wheel'))), v.get('L') == '1/1' and v.get('wheel') == -240, v)
    check('look', r.tag('the side buttons arrive as XBUTTON1/XBUTTON2 (%s %s)' % (v.get('X1'), v.get('X2'))), v.get('X1') == '1/1' and v.get('X2') == '1/1', v)
    # reports that arrive within one frame are delivered as one move (seen: 2 x 50 px under host load); a jump would be the window's half (320)
    check('look', r.tag('no jump: the largest single step is at most four reports (50 px each; largest %s)' % v.get('maxstep')), 0 < v.get('maxstep', 0) <= 200, v)


def raw_extra(r, v, start):
    check('raw', r.tag('raw input has relative motion only, the click and the wheel (absolute %s, down %s up %s wheel %s)' % (v.get('rawabs'), v.get('rawdown'), v.get('rawup'), v.get('rawwheel'))),
          v.get('rawabs') == 0 and v.get('rawdown') == 3 and v.get('rawup') == 3 and v.get('rawwheel') == -240, v)


def rawonly_extra(r, v, start):
    check('raw', r.tag('RIDEV_NOLEGACY: no WM_MOUSEMOVE and no button messages (moves %s, left %s)' % (v.get('moves'), v.get('L'))), v.get('moves') == 0 and v.get('L') == '0/0', v)


def di_extra(r, v, start):
    check('dimouse', r.tag('DirectInput8 buttons and wheel (down %s up %s wheel %s)' % (v.get('didown'), v.get('diup'), v.get('didz'))), v.get('didown') == 3 and v.get('diup') == 3 and v.get('didz') == -240, v)


def do_unlock(r, start):
    r.state['unlocked'] = r.wait_lock('off', r.state.get('last_lock_phase', start), 8)
    if r.switcher: r.state['tablet_back'] = r.wait_mouse(True)
    r.vm.move_to(*r.client(320, 240)); time.sleep(0.4); r.vm.move_to(*r.client(200, 100)); time.sleep(0.4)


def see_unlock(r, v, start):
    check('unlock', r.tag('the lock ends when the program shows its cursor and stops clipping'), r.state.get('unlocked'), r.c.all(r'AURORA CONSTRAINT[^\r\n]*', after=r.begin)[-4:])
    if r.switcher: check('unlock', r.tag('QEMU\'s active mouse is the tablet again'), r.state.get('tablet_back'), r.vm.mice())
    check('unlock', r.tag('the cursor is shown and follows the pointer again (client %s, wanted 200,100)' % v.get('last')), v.get('showing') == 1 and near(v.get('last'), (200, 100)), v)


def do_keys(r, start):
    vm = r.vm; held = ['w', 'a', 'shift', 'spc', 'ctrl', 'e', 'q', '1']
    vm.move_to(*r.client(320, 240)); vm.click(); time.sleep(0.4)
    for key in held: vm.key(key, True)
    time.sleep(1.2)
    for key in reversed(held): vm.key(key, False)
    time.sleep(0.4)
    for key in ('f1', 'f2', 'f3', 'f5', 'f10', 'f11', 'f12', 'tab', 'esc', 'up', 'down', 'left', 'right', 'ret'): vm.tap(key)
    vm.tap('alt'); time.sleep(0.5)


def see_keys(r, v, start):
    check('keys', r.tag('eight keys held at once are all down: window messages %s, GetAsyncKeyState %s, DirectInput %s' % (v.get('maxheld'), v.get('maxasync'), v.get('maxdi'))),
          v.get('maxheld', 0) >= 8 and v.get('maxasync', 0) >= 8 and v.get('maxdi', 0) >= 8, v)
    check('keys', r.tag('every key came up again (window messages %s held, GetAsyncKeyState %s)' % (v.get('heldnow'), v.get('asyncnow'))), v.get('heldnow') == 0 and str(v.get('asyncnow', '')).startswith('0['), v)
    keys = set(vk for vk in r.c.all(r'WI INFO input: key down vk=0x(\w+)', after=start))
    wanted = {'70': 'F1', '71': 'F2', '72': 'F3', '74': 'F5', '79': 'F10', '7a': 'F11', '7b': 'F12', '09': 'Tab', '1b': 'Esc', '26': 'Up', '28': 'Down', '25': 'Left', '27': 'Right', '0d': 'Enter', '12': 'Alt'}
    missing = [name for vk, name in wanted.items() if vk not in keys]
    check('keys', r.tag('function and control keys reach the focused program (F1-F3, F5, F10-F12, Tab, Esc, arrows, Enter, Alt)'), not missing, 'missing: %s' % missing)


def do_rawkeys(r, start):
    for key in ('w', 'a', 's', 'd', 'spc', 'shift', 'f5', 'up'): r.vm.tap(key)
    time.sleep(0.5)


def see_rawkeys(r, v, start):
    check('keys', r.tag('raw input (WM_INPUT) has every key press and release (%s down, %s up of 8)' % (v.get('rawkeydown'), v.get('rawkeyup'))), v.get('rawkeydown') == 8 and v.get('rawkeyup') == 8, v)


def do_gamekeys(r, start):
    c, vm = r.c, r.vm; r.state['last_lock_phase'] = start
    r.wait_lock('on', r.begin, 8)
    # Leaving fullscreen (the phase before) gives the window a new Wayland role: the keyboard leaves and enters again,
    # and the program is told (focus lost / gained). Keys typed in that instant (about 0.1 s) have no focus window in
    # Wine and are dropped - a known limit of the mode switch, not of the game keys: wait until the focus is back.
    end = time.time() + 5
    while time.time() < end:
        text = c.log()[r.begin:]
        if text.count('WI INFO input: focus gained') >= text.count('WI INFO input: focus lost'): break
        time.sleep(0.1)
    time.sleep(0.3); mark = len(c.log())
    vm.tap('f4'); vm.key('ctrl', True); vm.tap('spc'); vm.key('ctrl', False); vm.tap('meta_l'); time.sleep(1.0)
    log = c.log()[mark:]; keys = set(re.findall(r'WI INFO input: key down vk=0x(\w+)', log))
    check('keys', r.tag('a pointer-locked program gets F4, Ctrl+Space and the Windows key itself (Aurora\'s Launchpad and Spotlight keys)'), {'73', '20', '5b'} <= keys, sorted(keys))
    check('keys', r.tag('and Aurora opens nothing over it: the lock stays'), r.lock_lines(mark)[-1:] != ['off'] and r.vm.proc.poll() is None, log[-300:])
    vm.key('w', True); time.sleep(2.0)          # held into the next phase


def see_gamekeys(r, v, start):
    check('keys', r.tag('a key held for 2 s stays down (GetAsyncKeyState %s, messages: %s held)' % (v.get('asyncnow'), v.get('heldnow'))), '57,' in str(v.get('asyncnow', '')) and v.get('heldnow', 0) >= 1, v)


def do_fullkeys(r, start):
    """No pointer lock (the cursor is shown, nothing is clipped): what gives the program Aurora's keys is that its
    window is fullscreen and a Wine program's."""
    c, vm = r.c, r.vm; S = 'fullkeys'
    full = c.wait(r'WI INFO input: fullscreen 1 size=(\d+)x(\d+)', 10, after=start); time.sleep(1.5)
    check(S, r.tag('the program makes its window borderless and screen-sized (%s) and holds no pointer lock' % (full.group(0)[-14:] if full else None)),
          full and int(full.group(1)) >= 1900 and r.lock_lines(start)[-1:] != ['on'], (r.lock_lines(start), c.log()[-200:]))
    mark = len(c.log()); vm.tap('f4'); vm.key('ctrl', True); vm.tap('spc'); vm.key('ctrl', False); vm.tap('meta_l'); time.sleep(1.0)
    log = c.log()[mark:]; keys = set(re.findall(r'WI INFO input: key down vk=0x(\w+)', log))
    check(S, r.tag('a fullscreen Wine window gets F4, Ctrl+Space and the Windows key although it holds no pointer lock'), {'73', '20', '5b'} <= keys, sorted(keys))
    mark = len(c.log()); vm.key('alt', True); vm.tap('f4'); vm.key('alt', False); time.sleep(1.5); log = c.log()[mark:]
    check(S, r.tag('and Alt+F4: the program takes it itself, Aurora sends no close request'), 'alt+f4 taken by the program' in log and 'close request' not in log and vm.proc.poll() is None, log[-300:])
    c.shot('fullkeys-%d' % r.bits)


def native_checks(r):
    """A fullscreen window of a native Wayland program (arch/x86_64/gameio_fswin_user.c) is not a game: Aurora's keys
    stay Aurora's."""
    c, vm = r.c, r.vm; S = 'native'; start = c.log().rfind('WR START tag=fswin')
    ready = c.wait(r'FSWIN ready fullscreen=(\d) size=(\d+)x(\d+)', 40, after=start)
    if not check(S, 'a native Wayland program opens a fullscreen window (%s)' % (ready.group(0) if ready else None), ready and ready.group(1) == '1' and int(ready.group(2)) >= 1900, c.log()[-300:]): return
    time.sleep(1.0); vm.move_to(960, 540); vm.click(); time.sleep(0.5)

    def keys(after): return [(int(a), int(b)) for a, b in re.findall(r'FSWIN key code=(\d+) state=(\d)', c.log()[after:])]

    def colour(picture):
        """The share of the screen that shows the program's one colour."""
        if picture is None: return -1.0
        points = [(x, y) for x in range(24, 1920, 48) for y in range(20, 1080, 40)]
        return sum(picture.getpixel(point)[:3] == (0x20, 0x60, 0x40) for point in points) / len(points)

    mark = len(c.log()); vm.tap('a'); time.sleep(0.5); base = colour(c.shot('native-before'))
    check(S, 'it has the keyboard (the key A arrives) and covers the screen (%.0f%% of it is its colour, no pointer lock)' % (base * 100), (30, 1) in keys(mark) and base > 0.9 and r.lock_lines(start)[-1:] != ['on'], (keys(mark), base))
    mark = len(c.log()); vm.tap('f4'); time.sleep(1.5); shown = colour(c.shot('native-launchpad')); got = keys(mark)
    check(S, 'F4 over it opens Launchpad: Aurora keeps the key (the program does not get it; %.0f%% of the screen is still the program\'s colour)' % (shown * 100), (62, 1) not in got and 0 <= shown < 0.5, (got, shown))
    vm.tap('f4'); time.sleep(1.2); back = colour(c.shot('native-back'))
    mark = len(c.log()); vm.key('ctrl', True); vm.tap('spc'); vm.key('ctrl', False); time.sleep(1.2); shown = colour(c.shot('native-spotlight')); got = keys(mark)
    check(S, 'Launchpad closes again (%.0f%%) and Ctrl+Space opens Spotlight over the program (%.0f%%); Space does not reach the program' % (back * 100, shown * 100),
          back > 0.9 and (57, 1) not in got and 0 <= shown < back - 0.01, (got, back, shown))
    vm.tap('esc'); time.sleep(0.8)
    mark = len(c.log()); vm.tap('meta_l'); time.sleep(1.5); shown = colour(c.shot('native-super')); got = keys(mark)
    check(S, 'the Super key alone opens Launchpad (%.0f%%)' % (shown * 100), 0 <= shown < 0.5, (got, shown))
    vm.tap('esc'); time.sleep(1.0); mark = len(c.log()); vm.tap('b'); time.sleep(0.4)
    check(S, 'and the program has the keyboard again afterwards (the key B arrives)', (48, 1) in keys(mark), keys(mark))
    mark = len(c.log()); vm.key('alt', True); vm.tap('f4'); vm.key('alt', False)
    closed = c.wait(r'FSWIN close', 8, after=mark)
    check(S, 'Alt+F4 closes it: Aurora asks the window to close (xdg_toplevel.close; the program never sees F4)', closed and (62, 1) not in keys(mark), (keys(mark), c.log()[-300:]))


def do_focus(r, start):
    c, vm = r.c, r.vm; r.state['last_lock_phase'] = start
    r.wait_lock('on', r.begin, 8); mark = len(c.log())
    vm.key('alt', True); vm.tap('tab'); time.sleep(0.6); vm.key('alt', False)
    switched = c.wait(r'AURORA SWITCHED app=(\S+)', 8, after=mark); unlocked = r.wait_lock('off', mark, 6)
    check('focus', r.tag('Alt+Tab leaves a pointer-locked program and the lock ends'), switched and unlocked, c.all(r'AURORA (?:SWITCHED|CONSTRAINT)[^\r\n]*', after=mark))
    if r.switcher: check('focus', r.tag('QEMU\'s active mouse is the tablet while the other window has the focus'), r.wait_mouse(True), vm.mice())
    vm.key('w', False); time.sleep(0.5)          # released while the other window has the keyboard
    c.shot('focus-away-%d' % r.bits)
    mark2 = len(c.log()); vm.key('alt', True); vm.tap('tab'); time.sleep(0.6); vm.key('alt', False); time.sleep(1.0)
    check('focus', r.tag('Alt+Tab back: the program is active and locks the pointer again'), r.wait_lock('on', mark2, 8), c.all(r'(?:AURORA (?:SWITCHED|CONSTRAINT)|WI INFO input: (?:activate|focus))[^\r\n]*', after=mark)[-8:])
    if r.switcher: check('focus', r.tag('and QEMU\'s active mouse is the relative one again'), r.wait_mouse(False), vm.mice())
    r.state['settled'] = r.settle_lock(); r.look_motion()


def see_focus(r, v, start):
    check('focus', r.tag('mouselook after returning: the summed motion is what was sent (got %s,%s)' % (v.get('dx'), v.get('dy'))), v.get('dx') == 2000 and v.get('dy') == 200, v)
    check('focus', r.tag('the key released while the other window had the focus is not stuck for GetAsyncKeyState (%s); the program is the foreground window again (%s)' % (v.get('asyncnow'), v.get('foreground'))),
          '57,' not in str(v.get('asyncnow', '')) and v.get('foreground') == 1, v)
    result.setdefault('notes', []).append('%d-bit: window messages show %s key(s) held after the focus change (Windows semantics: the key-up goes to the window that has the focus; WM_KILLFOCUS/WM_ACTIVATE tell the program)' % (r.bits, v.get('heldnow')))
    check('focus', r.tag('the program saw the deactivation and the activation (%s/%s)' % (v.get('deact'), v.get('act'))), v.get('deact', 0) >= 1 and v.get('act', 0) >= 1, v)


def do_desktop(r, start):
    c, vm = r.c, r.vm; r.state['last_lock_phase'] = start
    r.wait_lock('on', r.begin, 8); mark = len(c.log())
    vm.key('meta_l', True); vm.tap('d'); vm.key('meta_l', False); time.sleep(1.0)
    shown = c.wait(r'AURORA SHOW DESKTOP on', 6, after=mark)
    check('desktop', r.tag('Super+D stays with Aurora for a pointer-locked program: the desktop is shown and the lock ends'), shown and r.wait_lock('off', mark, 6), r.lock_lines(mark))
    check('desktop', r.tag('the program did not get the D of Super+D'), not re.search(r'WI INFO input: key down vk=0x44', c.log()[mark:]), '')
    if r.switcher: check('desktop', r.tag('the active mouse of QEMU is the tablet again'), r.wait_mouse(True), vm.mice())
    c.shot('show-desktop-%d' % r.bits)
    mark2 = len(c.log()); vm.key('meta_l', True); vm.tap('d'); vm.key('meta_l', False); time.sleep(1.0)
    vm.move_to(*r.client(320, 240)); vm.click(); time.sleep(1.0)
    check('desktop', r.tag('Super+D again and a click in the window: the program is active and locks the pointer again'), r.wait_lock('on', mark2, 8),
          (r.lock_lines(mark2), c.all(r'WI INFO input: (?:activate state=\d|focus \w+)', after=mark2)[-6:]))


def do_exit(r, start):
    r.state['last_lock_phase'] = start; r.wait_lock('on', r.begin, 8); time.sleep(0.5)


ACTIONS = {'free': do_free, 'look': do_locked('look', 'ClipCursor + hidden cursor + SetCursorPos mouselook'), 'raw': do_locked('raw', 'raw input'),
           'rawonly': do_locked('raw', 'raw input, RIDEV_NOLEGACY, hidden cursor, no ClipCursor'), 'dimouse': do_locked('dimouse', 'DirectInput8 exclusive mouse'),
           'recentre': do_locked('recentre', 'hidden cursor + SetCursorPos(centre), no ClipCursor', buttons=False), 'unlock': do_unlock, 'keys': do_keys, 'gamekeys': do_gamekeys,
           'focus': do_focus, 'desktop': do_desktop, 'exit': do_exit, 'rawkeys': do_rawkeys, 'fullkeys': do_fullkeys}
VERIFY = {'free': see_free, 'look': see_motion('look', 'mouselook from WM_MOUSEMOVE', 'dx', 'dy', look_extra), 'raw': see_motion('raw', 'raw input (WM_INPUT)', 'rawdx', 'rawdy', raw_extra),
          'rawonly': see_motion('raw', 'raw input without legacy messages', 'rawdx', 'rawdy', rawonly_extra), 'dimouse': see_motion('dimouse', 'DirectInput8 buffered mouse data', 'didx', 'didy', di_extra),
          'recentre': see_motion('recentre', 'mouselook by re-centring alone', 'dx', 'dy'), 'unlock': see_unlock, 'keys': see_keys, 'rawkeys': see_rawkeys, 'gamekeys': see_gamekeys, 'focus': see_focus}

vm = servers = switcher = faulty = None; fault_errors = [None]
try:
    programs = io.build_programs(WORK / 'bin', ['wiinput'], BITS)
    script = guest_script(); (WORK / 'wine-test.script').write_text(script)
    files = io.tree_files(script, args.disk_build)
    for name, path in programs.items(): files['home/nexus/wi/' + name] = path
    if NATIVE: files['home/nexus/wi/gameio-fswin'] = io.build_wayland(WORK / 'bin', 'gameio_fswin_user.c', 'gameio-fswin')
    launcher = aurora_vm.module('launcher_input', ROOT / 'arch/x86_64/launcher_input.py') if (ROOT / 'arch/x86_64/launcher_input.py').is_file() else None
    use_launcher = bool(launcher) and not args.no_launcher and args.pointer == 'switch'
    servers = wine_host.HostServers(args.http_port, args.tcp_port)
    pipe = launcher.pipe_name() if use_launcher else None

    def start_switch(machine):
        # as build.py does right after QEMU's start: the monitor is the launcher's named pipe (QEMU waits for its client)
        global switcher, faulty
        faulty = io.Faulty(launcher.PipeChannel(pipe)); switcher = launcher.PointerSwitch(machine.serial, faulty, alive=lambda: machine.proc.poll() is None); switcher.start()
        if not switcher.wait_connected(30): raise RuntimeError('the launcher\'s pointer switch did not get its monitor pipe')

    vm = io.IoVm(WORK, args.disk, files, args.qmp_port, args.accel, smp=args.smp, memory=args.memory, pointer=args.pointer, audio='ac97',
                 extra=launcher.launch_arguments(pipe) if use_launcher else (), started=start_switch if use_launcher else None)
    result['accel'] = vm.accel; result['launcher_switch'] = use_launcher
    c = io.Conductor(vm, servers); r = Run(vm, c, switcher); r.faulty = faulty
    vm.wait(r'AURORA READY', seconds=300); result['mice_at_boot'] = vm.mice()
    if use_launcher: check('switch', 'after boot QEMU\'s active mouse is the tablet (absolute; the PS/2 mouse is there too)', r.wait_mouse(True, 20) and len(vm.mice()) >= 2, vm.mice())
    handled = set(); deadline = time.time() + 2400

    def gate(name):
        if name == 'native': native_checks(r); return
        if name == 'other':
            r.other = c.window(r'Untitled - Notepad', 300, after=0); check('window', 'a second program (notepad) is open for the focus tests', r.other, ''); return
        m = re.fullmatch(r'ready(\d+)', name)
        if m:
            bits = int(m.group(1)); r.bits = bits; r.begin = c.log().rfind('WR START tag=in%d' % bits); r.state = {'previous': None}
            ready = c.wait(r'WI INFO input: ready bits=%d hwnd=\S+ client=(-?\d+),(-?\d+) size=(\d+),(\d+)' % bits, 240, after=r.begin)
            win = c.window('Wine Input Test', 60, after=r.begin)
            if check('window', 'wiinput%d: the window appears (GDI, 640x480 client)' % bits, ready and win, (bool(ready), win)):
                r.window = win; r.origin = (win[2] + int(ready.group(1)), win[3] + int(ready.group(2)))
                time.sleep(1.0); vm.move_to(*r.client(320, 240)); vm.click(); time.sleep(0.8)
            else: r.window = None
            return
        m = re.fullmatch(r'(?:p(\d+)|end)_?(\d+)', name)
        if not m or not r.window: return
        serial = int(m.group(1)) if m.group(1) else None; table = {s: (n, w) for s, n, w in phases(r.bits)}
        start = r.phase_start(serial) if serial else None
        previous = r.state.get('previous')
        if previous and previous[1] in VERIFY:
            v = r.report(previous[0])
            if check(previous[1], r.tag('report of the phase "%s"' % previous[1]), v, ''): VERIFY[previous[1]](r, v, previous[2])
        if serial is None:
            if r.bits == BITS[0]:   # the program dies while it holds the pointer
                mark = r.state.get('last_lock_phase', r.begin)
                died = c.wait(r'WI INFO input: die', 20, after=mark); gone = r.wait_lock('off', mark, 10) if died else False
                check('exit', 'a program that dies while it holds the pointer: Aurora ends the lock', died and gone, c.all(r'AURORA CONSTRAINT[^\r\n]*', after=mark)[-4:])
                if r.switcher: check('exit', 'and QEMU\'s active mouse is the tablet again', r.wait_mouse(True), vm.mice())
                time.sleep(1.5); vm.move_to(700, 500); time.sleep(0.6); a = c.shot('after-exit-a'); vm.move_to(900, 620); time.sleep(0.6); b = c.shot('after-exit-b')
                if a and b:
                    def box(p, x, y): return [p.getpixel((x + i, y + j)) for i in range(0, 12, 2) for j in range(0, 16, 2)]
                    drawn = box(a, 700, 500) != box(b, 700, 500) and box(a, 900, 620) != box(b, 900, 620); shown = c.all(r'AURORA HOST CURSOR (?:on|off)', after=0)
                    if shown: check('exit', 'the host shows the cursor again (nexus.cursor=host): Aurora hands it over and draws none itself', shown[-1].endswith('on') and not drawn, (shown[-3:], drawn))
                    else: check('exit', 'Aurora draws its own cursor again and it follows the pointer', drawn, '')
            return
        phase_name = table[serial][0]
        if not check(phase_name, r.tag('phase "%s" starts' % phase_name), start is not None, c.log()[-300:]): r.state['previous'] = None; return
        if table[serial][1].find('hide') >= 0 and phase_name not in ('gamekeys', 'focus', 'desktop', 'exit'): r.state['last_lock_phase'] = start
        ACTIONS[phase_name](r, start); r.state['previous'] = (serial, phase_name, start)

    while time.time() < deadline:
        log = vm.text()
        for m in re.finditer(r'\[64\] WR GATE WAIT (\S+)\n', log):   # whole lines only: a line the guest is still writing is no gate name yet
            name = m.group(1)
            if name in handled: continue
            handled.add(name); print('-- gate', name, flush=True)
            try: gate(name)
            except Exception as error:
                import traceback; traceback.print_exc(); check('run', 'gate %s' % name, False, repr(error))
            servers.open_gate(name)
        if re.search(r'\[64\] WR DONE failures=\d+', log) or vm.proc.poll() is not None: break
        time.sleep(0.3)
    log = vm.text(); done = re.search(r'\[64\] WR DONE failures=(\d+)', log)
    check('run', 'guest script finished', done, log[-400:])
    for bits in BITS[1:]:
        status, _ = c.end('in%d' % bits); check('run', 'wiinput%d exits 0 after "quit"' % bits, status == '0', status)
    if NATIVE: status, _ = c.end('fswin'); check('native', 'the native program ended by itself after the close request (status %s)' % status, status == '0', status)
    kernel = [line for line in log.splitlines() if 'KERNEL_FAULT' in line]
    check('run', 'no kernel fault', not kernel, kernel[:5])
    result['wine_errors'] = sorted(set(re.findall(r'\| [0-9a-f]{4}:err:[^\r\n]*', log)))[:40]
    result['constraints'] = re.findall(r'AURORA (?:CONSTRAINT|GAME)[^\r\n]*', log)[:120]
    if switcher:
        result['launcher_log'] = switcher.events[:160]
        check('switch', 'the launcher\'s pointer switch ran the whole session on its one pipe connection with no error but the injected ones (%d switches, %d polls, %d errors)' % (switcher.switches, switcher.polls, switcher.errors),
              switcher.is_alive() and switcher.opens == 1 and switcher.switches >= 2 and switcher.errors == (fault_errors[0] or 0), (switcher.error, switcher.events[-4:]))
    result['passed'] = all(item['ok'] for item in checks)
finally:
    if switcher: switcher.stop()
    if vm: vm.close()
    if servers: servers.close()
    result['seconds'] = round(time.time() - started, 1)
    result['failed'] = [item for item in checks if not item['ok']]
    (WORK / 'result.json').write_text(json.dumps(result, indent=1) + '\n')
print('PASS Windows games input (%d checks)' % len(checks) if result['passed'] else 'FAIL Windows games input: %d of %d checks failed' % (len(result['failed']), len(checks)))
sys.exit(0 if result['passed'] or args.baseline else 1)
