"""Windows games on NexusOS: game controllers of a Windows program under Wine - XInput (every DLL version), DirectInput8
and Windows.Gaming.Input - with mapping, rumble and hot-plug checked against a scripted controller.

    python -I tests/test_wine_io_pad.py WORK --disk PREPARED.img [--bits 64,32] [--kinds x360,xone,ds4,generic,ffstick] [--smp 2]
           [--accel auto|whpx|tcg] [--qmp-port 4964] [--http-port 9364] [--baseline] [--vpad]

The controller is arch/x86_64/gameio_pad_user.c (built here): a uinput device that looks like the pad its Linux driver
presents (Xbox 360, Xbox One, DualShock 4, a generic HID pad) and plays one control at a time: A B X Y LB RB Back Start
Guide L3 R3, D-pad up/down/left/right, each stick to its four ends, both triggers. The Windows side is
tests/wine/wipad.c, which prints every state change of the API it watches.
  xinput    every XInput DLL (1_4, 1_3, 9_1_0, 1_2, 1_1, uap) finds the pad in slot 0 with its capabilities
  mapping   XInputGetState, DirectInput8 (c_dfDIJoystick2) and Windows.Gaming.Input.Gamepad each see the pattern in order
            with the right buttons, stick directions (up is positive in XInput and WGI) and trigger values
  rumble    XInputSetState and Gamepad.put_Vibration reach the pad as FF_RUMBLE with their magnitudes; a DirectInput
            constant-force effect reaches a force-feedback joystick (FF_CONSTANT) - pads that only rumble have no
            DirectInput force feedback, as on Windows
  hotplug   a program that is already running sees a pad arrive and go (XInput slot, DirectInput enumeration, WGI list)
  kinds     the DualShock 4, a generic HID pad and a force-feedback joystick through DirectInput (they are not XInput
            devices on Windows either); the DualShock 4 needs the winebus DisableHidraw default (gameio_install.py)
  vpad      (--vpad) the kernel's built-in virtual Xbox 360 pad (boot option vpad) is found by XInput
Needs libSDL2-2.0.so.0 on the disk (arch/x86_64/gameio_install.py): Wine's winebus.so reads controllers through SDL.
Result: WORK/result.json, serial.log."""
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
ap.add_argument('--bits', default='64,32'); ap.add_argument('--kinds', default='x360,xone,ds4,generic,ffstick')
ap.add_argument('--smp', type=int, default=2); ap.add_argument('--memory', type=int, default=2048)
ap.add_argument('--accel', default='auto', choices=('auto', 'whpx', 'tcg', 'whpx-apic'))
ap.add_argument('--qmp-port', type=int, default=4964); ap.add_argument('--http-port', type=int, default=9364); ap.add_argument('--tcp-port', type=int, default=9365)
ap.add_argument('--winedebug', default='err+all,fixme-all'); ap.add_argument('--baseline', action='store_true'); ap.add_argument('--vpad', action='store_true')
ap.add_argument('--stage-sdl', type=Path, help='stage this libSDL2-2.0.so.0 into the overlay (a disk without gameio_install.py)')
args = ap.parse_args(); args.winedebug = args.winedebug.replace('/', ',')
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
BITS = [int(b) for b in args.bits.replace('+', ',').split(',')]; KINDS = args.kinds.replace('+', ',').split(',')   # '+' works as the list separator too: cmd.exe splits batch arguments at commas
EXE = '/home/nexus/wi/'; PAD = EXE + 'gameio-pad'
started = time.time(); checks = []
result = {'test': 'wine_io_pad', 'passed': False, 'bits': BITS, 'kinds': KINDS, 'checks': checks, 'seen': {}}


def check(suite, name, ok, detail=''):
    checks.append({'suite': suite, 'check': name, 'ok': bool(ok), 'detail': str(detail)[:900]})
    print('%s %-8s %s%s' % ('PASS' if ok else 'FAIL', suite, name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)
    return bool(ok)


STEPS = ['a', 'b', 'x', 'y', 'lb', 'rb', 'back', 'start', 'guide', 'l3', 'r3', 'up', 'down', 'left', 'right', 'lx+', 'lx-', 'ly+', 'ly-', 'rx+', 'rx-', 'ry+', 'ry-', 'lt', 'rt']
XINPUT = {0x1000: 'a', 0x2000: 'b', 0x4000: 'x', 0x8000: 'y', 0x0100: 'lb', 0x0200: 'rb', 0x0020: 'back', 0x0010: 'start', 0x0400: 'guide', 0x0040: 'l3', 0x0080: 'r3',
          0x0001: 'up', 0x0002: 'down', 0x0004: 'left', 0x0008: 'right'}
WGI = {4: 'a', 8: 'b', 16: 'x', 32: 'y', 1024: 'lb', 2048: 'rb', 2: 'back', 1: 'start', 4096: 'l3', 8192: 'r3', 64: 'up', 128: 'down', 256: 'left', 512: 'right'}
POV = {0: 'up', 18000: 'down', 27000: 'left', 9000: 'right'}


def distinct(names):
    """The sequence of control names with repeats and neutral states (None) removed."""
    out = []
    for n in names:
        if n and (not out or out[-1] != n): out.append(n)
    return out


def xinput_sequence(text):
    names = []
    for m in re.finditer(r'WI INFO pad: x t=\S+ buttons=0x(\w+) lx=(-?\d+) ly=(-?\d+) rx=(-?\d+) ry=(-?\d+) lt=(\d+) rt=(\d+)', text):
        buttons, lx, ly, rx, ry, lt, rt = int(m.group(1), 16), *map(int, m.groups()[1:])
        name = XINPUT.get(buttons) if buttons else None
        for value, plus, minus in ((lx, 'lx+', 'lx-'), (ly, 'ly-', 'ly+'), (rx, 'rx+', 'rx-'), (ry, 'ry-', 'ry+')):     # XInput: up is positive, evdev: down
            if value > 24000: name = plus
            elif value < -24000: name = minus
        if lt > 200: name = 'lt'
        if rt > 200: name = 'rt'
        names.append(name)
    return distinct(names)


def wgi_sequence(text):
    names = []
    for m in re.finditer(r'WI INFO pad: w t=\S+ buttons=0x(\w+) lx=(\S+) ly=(\S+) rx=(\S+) ry=(\S+) lt=(\S+) rt=(\S+)', text):
        buttons = int(m.group(1), 16); lx, ly, rx, ry, lt, rt = map(float, m.groups()[1:])
        name = WGI.get(buttons) if buttons else None
        for value, plus, minus in ((lx, 'lx+', 'lx-'), (ly, 'ly-', 'ly+'), (rx, 'rx+', 'rx-'), (ry, 'ry-', 'ry+')):
            if value > 0.75: name = plus
            elif value < -0.75: name = minus
        if lt > 0.8: name = 'lt'
        if rt > 0.8: name = 'rt'
        names.append(name)
    return distinct(names)


def dinput_states(text):
    """[(buttons, pov, (x, y, z, rx, ry, rz))] of the DirectInput watch."""
    return [(int(m.group(1), 16), int(m.group(8)), tuple(int(m.group(i)) for i in range(2, 8)))
            for m in re.finditer(r'WI INFO pad: d t=\S+ buttons=0x(\w+) x=(-?\d+) y=(-?\d+) z=(-?\d+) rx=(-?\d+) ry=(-?\d+) rz=(-?\d+) pov=(-?\d+)', text)]


def guest_script():
    s = io.Script(args.http_port, args.winedebug); s.prefix(); s.mark('PHASE pad')
    s.bg('probe', EXE + 'gameio-probe', '7'); s.cmd('sleep', '1500'); s.run('probepad', 60, PAD, 'x360', '--delay', '300', '--cycles', '0', '--linger', '2500'); s.wait('probe', 60)
    def watch(tag, bits, *words): s.bg(tag, io.WINE, EXE + 'wipad%d.exe' % bits, *map(str, words))
    first = True
    for bits in [] if args.vpad else BITS:
        b = str(bits)
        for kind in KINDS if bits == BITS[0] else KINDS[:1]:
            go = EXE + 'go-%s-%s' % (kind, b); s.cmd('rm', go)
            s.bg('pad_%s_%s' % (kind, b), PAD, kind, '--wait', go, '--delay', '500', '--step', '400', '--linger', '18000' if kind == KINDS[0] or kind == 'ffstick' else '11000'); s.cmd('sleep', '1500')
            xbox = kind in ('x360', 'xone')
            if xbox and first: s.run('xinput' + b, 180, io.WINE, EXE + 'wipad%d.exe' % bits, 'xinput')
            if xbox: watch('xw_%s_%s' % (kind, b), bits, 'xwatch', 'xinput1_4.dll' if kind == 'x360' else 'xinput1_3.dll', 22); watch('ww_%s_%s' % (kind, b), bits, 'wgi', 22)
            watch('dw_%s_%s' % (kind, b), bits, 'dinput', 22)
            s.cmd('sleep', '7000'); s.cmd('write', go, 'go')
            for tag in (['xw', 'ww'] if xbox else []) + ['dw']: s.wait('%s_%s_%s' % (tag, kind, b), 120)
            if xbox and kind == KINDS[0]:      # the pad lingers 9 s after its pattern: rumble
                s.run('xr' + b, 60, io.WINE, EXE + 'wipad%d.exe' % bits, 'xrumble', 'xinput1_4.dll')
            if kind == 'ffstick': s.run('dr' + b, 60, io.WINE, EXE + 'wipad%d.exe' % bits, 'dirumble')
            s.wait('pad_%s_%s' % (kind, b), 60); first = False
        # hot-plug: the program runs first, then a pad comes for 4 s and goes
        watch('hp' + b, bits, 'hotplug', 24); s.cmd('sleep', '8000')
        s.run('plug' + b, 60, PAD, 'x360', '--delay', '300', '--cycles', '0', '--linger', '4000'); s.wait('hp' + b, 120)
    if args.vpad: s.run('vpad', 180, io.WINE, EXE + 'wipad%d.exe' % BITS[0], 'xwatch', 'xinput1_4.dll', '9')
    s.finish(); return s.text()


vm = servers = None
try:
    programs = io.build_programs(WORK / 'bin', ['wipad'], BITS)
    script = guest_script(); (WORK / 'wine-test.script').write_text(script)
    files = io.tree_files(script)
    for name, path in programs.items(): files['home/nexus/wi/' + name] = path
    files['home/nexus/wi/gameio-pad'] = io.build_linux(WORK / 'bin', 'gameio_pad_user.c', 'gameio-pad')
    files['home/nexus/wi/gameio-probe'] = io.build_linux(WORK / 'bin', 'gameio_probe_user.c', 'gameio-probe')
    if args.stage_sdl: files['usr/lib/x86_64-linux-gnu/libSDL2-2.0.so.0'] = args.stage_sdl.resolve()
    servers = wine_host.HostServers(args.http_port, args.tcp_port)
    vm = io.IoVm(WORK, args.disk, files, args.qmp_port, args.accel, smp=args.smp, memory=args.memory, audio=None, cmdline='vpad' if args.vpad else None)
    result['accel'] = vm.accel; c = io.Conductor(vm, servers)
    vm.wait(r'AURORA READY', seconds=300); deadline = time.time() + 3000
    while time.time() < deadline:
        log = vm.text()
        if re.search(r'\[64\] WR DONE failures=\d+', log) or vm.proc.poll() is not None: break
        time.sleep(1)
    log = vm.text(); done = re.search(r'\[64\] WR DONE failures=(\d+)', log)
    check('run', 'guest script finished', done, log[-400:])

    def summary(tag):
        text = c.output(tag); m = re.search(r'WI SUMMARY \S+ bits=\d+ pass=(\d+) fail=(\d+)', text)
        return text, m, [d for k, t, d in io.wi_lines(text) if k == 'FAIL']

    probe = c.output('probe'); result['probe'] = [l for l in probe.splitlines() if l.startswith('GP ')]
    times = re.findall(r'GP dir \S+ mtime=(\S+)', probe); events = re.findall(r'GP inotify event mask=0x(\w+) name=(\S+)', probe)
    check('kernel', '/dev/input has a modification time that changes when a controller comes and goes (SDL rescans on it)', len(set(times)) >= 2 and all(float(t) > 0 for t in times), times)
    check('kernel', 'inotify on /dev/input reports the event node created and deleted (SDL hot-plug without udev)',
          any(int(m, 16) & 0x100 and n.startswith('event') for m, n in events) and any(int(m, 16) & 0x200 and n.startswith('event') for m, n in events), events)
    node = re.search(r'GP node /dev/input/event\d+ [^\r\n]*"Microsoft X-Box 360 pad"[^\r\n]*', probe)
    check('kernel', 'the event node of the pad: JSIOCGNAME fails, ids and name by EVIOCGID/EVIOCGNAME, joystick by its key/abs bits, rumble, opens read-write',
          node and 'JSIOCGNAME=-1' in node.group(0) and '045e:028e' in node.group(0) and 'joystick=1' in node.group(0) and 'rumble=1' in node.group(0) and 'rw=ok' in node.group(0), node.group(0) if node else probe[-400:])
    first = True
    for bits in [] if args.vpad else BITS:
        b = str(bits)
        for kind in KINDS if bits == BITS[0] else KINDS[:1]:
            xbox = kind in ('x360', 'xone'); label = '%s, %d-bit' % (kind, bits)
            pad = c.output('pad_%s_%s' % (kind, b)); steps = re.findall(r'PAD step=\d+ name=(\S+)', pad)
            check('pad', '%s: the uinput controller played its %d steps' % (label, len(STEPS)), steps == STEPS and 'PAD gone' in pad, pad[-300:])
            if xbox and first:
                text, m, failed = summary('xinput' + b)
                check('xinput', '%s: every XInput DLL finds the controller in slot 0 with its capabilities (%s)' % (label, m.group(0) if m else 'no summary'), m and m.group(2) == '0' and int(m.group(1)) >= 24, failed[:6] or text[-300:])
            if xbox:
                text, m, failed = summary('xw_%s_%s' % (kind, b)); seen = xinput_sequence(text); result['seen']['xinput/%s/%s' % (kind, b)] = seen
                wanted = [s for s in STEPS if s != 'guide']
                check('mapping', '%s: XInputGetState sees every control in order with the right button, direction and trigger' % label, seen == wanted and m and m.group(2) == '0', (seen, failed[:3]))
                text, m, failed = summary('ww_%s_%s' % (kind, b)); seen = wgi_sequence(text); result['seen']['wgi/%s/%s' % (kind, b)] = seen
                check('mapping', '%s: Windows.Gaming.Input.Gamepad sees every control in order' % label, seen == wanted and m, (seen, failed[:3], text[-200:]))
                check('rumble', '%s: Gamepad.put_Vibration is accepted' % label, m and not [f for f in failed if 'put_Vibration' in f], failed[:3])
            text, m, failed = summary('dw_%s_%s' % (kind, b)); states = dinput_states(text)
            buttons = distinct([s[0] or None for s in states]); povs = distinct([POV.get(s[1]) for s in states])
            result['seen']['dinput/%s/%s' % (kind, b)] = {'buttons': ['0x%x' % v for v in buttons], 'pov': povs, 'info': [d for k, t, d in io.wi_lines(text) if k == 'INFO' and 'dinput' in d][:3]}
            check('mapping', '%s: DirectInput8 lists the controller and follows it (%s)' % (label, m.group(0) if m else 'no summary'), m and m.group(2) == '0', failed[:4] or text[-300:])
            enough = 10 if xbox else 8      # pads without analogue triggers: SDL's mapping turns two buttons into the trigger axes; the joystick has 8
            check('mapping', '%s: DirectInput8 sees at least %d buttons one at a time, each on its own bit (%d seen)' % (label, enough, len(buttons)),
                  len(buttons) >= enough and all(v & (v - 1) == 0 for v in buttons[:enough]) and len(set(buttons[:enough])) == enough, ['0x%x' % v for v in buttons])
            if xbox: check('mapping', '%s: DirectInput8 has them in the Xbox order A B X Y LB RB Back Start L3 R3 (bits 0-9)' % label, [v for v in buttons if v < 0x400][:10] == [1 << i for i in range(10)], ['0x%x' % v for v in buttons])
            check('mapping', '%s: DirectInput8 sees the D-pad as a POV hat: up, down, left, right' % label, povs == ['up', 'down', 'left', 'right'], povs)
            ends = set()
            for _, _, axes in states:
                for i, v in enumerate(axes):
                    if v < 2000: ends.add((i, 0))
                    elif v > 63000: ends.add((i, 1))
            check('mapping', '%s: DirectInput8 sees both ends of at least four axes (%d axis ends seen)' % (label, len(ends)), len({i for i, _ in ends if (i, 0) in ends and (i, 1) in ends}) >= 4, sorted(ends))
            if xbox and kind == KINDS[0]:
                rumbles = [(int(a), int(w)) for a, w in re.findall(r'PAD rumble strong=(\d+) weak=(\d+)', pad)]; result['seen']['rumble/%s' % b] = rumbles
                text, m, failed = summary('xr' + b)
                check('rumble', '%s: XInputSetState(40000, 20000) reaches the controller as FF_RUMBLE with these magnitudes' % label, m and m.group(2) == '0' and any(abs(a - 40000) < 700 and abs(w - 20000) < 700 for a, w in rumbles), (rumbles, failed[:3]))
                check('rumble', '%s: the rumble stops again' % label, 'PAD rumble stop' in pad or (rumbles and rumbles[-1] == (0, 0)), pad[-300:])
            if kind == 'ffstick':
                effects = re.findall(r'PAD (?:rumble strong=\d+ weak=\d+|effect type=0x\w+ level=-?\d+ length=\d+)', pad); result['seen']['dinput-ff/%s' % b] = effects
                text, m, failed = summary('dr' + b)
                check('rumble', '%s: DirectInput8 reports force feedback and its constant-force effect is played on the device (FF_CONSTANT 0x52)' % label,
                      m and m.group(2) == '0' and any('type=0x52' in e for e in effects), (effects, failed[:3], text[-200:]))
            first = False
        text = c.output('hp' + b); plugs = re.findall(r'WI INFO pad: plug t=(\S+) api=(\w+) (?:slot=0 connected|count)=(\d+)', text); result['seen']['hotplug/%s' % b] = plugs
        for api in ('xinput', 'dinput', 'wgi'):
            states = [int(v) for _, a, v in plugs if a == api]
            check('hotplug', '%d-bit: a running program sees the controller arrive and go through %s' % (bits, {'xinput': 'XInput', 'dinput': 'DirectInput', 'wgi': 'Windows.Gaming.Input'}[api]),
                  states[:3] == [0, 1, 0], plugs)
    if args.vpad:
        text = c.output('vpad'); seen = set(xinput_sequence(text))
        check('vpad', 'the kernel\'s virtual Xbox 360 pad (boot option vpad) reaches XInput: A, B, left stick and left trigger of its pattern', {'a', 'b', 'lx+', 'lx-', 'lt'} <= seen, sorted(seen))
    kernel = [line for line in log.splitlines() if 'KERNEL_FAULT' in line]
    check('run', 'no kernel fault', not kernel, kernel[:5])
    result['wine_errors'] = sorted(set(re.findall(r'\| [0-9a-f]{4}:err:[^\r\n]*', log)))[:40]
    result['passed'] = all(item['ok'] for item in checks)
finally:
    if vm: vm.close()
    if servers: servers.close()
    result['seconds'] = round(time.time() - started, 1)
    result['failed'] = [item for item in checks if not item['ok']]
    (WORK / 'result.json').write_text(json.dumps(result, indent=1) + '\n')
print('PASS Windows games controllers (%d checks)' % len(checks) if result['passed'] else 'FAIL Windows games controllers: %d of %d checks failed' % (len(result['failed']), len(checks)))
sys.exit(0 if result['passed'] or args.baseline else 1)
