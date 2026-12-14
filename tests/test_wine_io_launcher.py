"""The desktop launcher's pointer without any game: seamless and absolute, exactly as before the games round.

    python -I tests/test_wine_io_launcher.py WORK --disk PREPARED.img [--modes desktop,chrome,noswitch] [--qmp-port 4967]

Since the games round the launcher's USB tablet is not bound to the display, the PS/2 mouse is a second pointer and
arch/x86_64/launcher_input.py may switch QEMU's active mouse. This test boots the machine build.py builds - its own
desktop_machine_options() / desktop_cpu_options() / desktop_audio_options() and launcher_input.launch_arguments() (the
monitor on a named pipe, connected by launcher_input.PointerSwitch as build.py connects it), with
only what a headless run needs changed (`-display none` for `-display sdl`, an overlay for the disk, the `none` audio
backend) - and samples `query-mice` five times a second for the whole session:
  desktop   Aurora: from QEMU's start through AURORA READY, pointer moves, clicks, the wheel, Launchpad and Spotlight
  chrome    the Chrome session (fw_cfg opt/nexus/session=chrome) until Chrome's window is up, then pointer moves
  noswitch  Aurora without the launcher's switch (no monitor pipe: what build.py starts when the pipe cannot be
            connected, and on hosts without named pipes): the guest's own first poll of the tablet makes it the active mouse
In every mode: QEMU's active mouse (what its SDL window asks before every event: qemu_input_is_absolute) is the tablet
from the guest's first poll on and never relative afterwards, so the window stays in its seamless absolute mode (no
grab, no click needed); the switch thread issues nothing but its one initial `mouse_set` to the tablet; absolute
positions arrive (Aurora's cursor is drawn where the pointer was put) and buttons go to the tablet.
--gpu: build.py's desktop_machine_options(gpu=True) must differ from the default only in the video device and the
display option (checked here without booting: a GL display cannot run headless on this host) - the pointer devices and
their routing are the same lines.
Result: WORK/result.json."""
from pathlib import Path
import argparse
import json
import re
import subprocess
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import aurora_vm  # noqa: E402
import overlay_stage  # noqa: E402
import wine_io_vm as io  # noqa: E402

ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path); ap.add_argument('--disk', type=Path, required=True)
ap.add_argument('--modes', default='desktop,chrome,noswitch'); ap.add_argument('--qmp-port', type=int, default=4967)
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
build = aurora_vm.module('launcher_test_build', ROOT / 'arch/x86_64/build.py')
launcher = aurora_vm.module('launcher_test_input', ROOT / 'arch/x86_64/launcher_input.py')
checks = []; result = {'test': 'wine_io_launcher', 'passed': False, 'checks': checks, 'modes': {}}


def check(mode, name, ok, detail=''):
    checks.append({'mode': mode, 'check': name, 'ok': bool(ok), 'detail': str(detail)[:700]})
    print('%s %-8s %s%s' % ('PASS' if ok else 'FAIL', mode, name, '' if ok else '  (%s)' % str(detail)[:400]), flush=True)
    return bool(ok)


# ---- the launcher's machine: --gpu changes the video device and the display only
plain = [str(a) for a in build.desktop_machine_options(Path('DISK'), False, False, False)]
gpu = [str(a) for a in build.desktop_machine_options(Path('DISK'), True, False, False)]
different = [(a, b) for a, b in zip(plain, gpu) if a != b]
check('gpu', '--gpu differs from the default machine only in the video device and the display option (same keyboard, tablet and PS/2 lines)',
      len(plain) == len(gpu) and all(('virtio-vga' in a and 'virtio-vga-gl' in b) or (a == 'sdl' and b == 'sdl,gl=on') for a, b in different) and len(different) == 2, different)
check('gpu', 'the tablet is on xHCI and not bound to the display; the keyboard is', 'usb-tablet,bus=xhci.0' in plain and 'usb-kbd,bus=xhci.0,display=video0' in plain, plain)


def session(mode):
    work = WORK / mode; work.mkdir(exist_ok=True); serial = work / 'serial.log'; serial.unlink(missing_ok=True); overlay = work / 'overlay.qcow2'
    io.quiet_wait()
    files = {'sbin/init': aurora_vm.OUT / 'desktop.elf', 'bin/aurora-app': aurora_vm.OUT / 'aurora_app.elf'}
    if mode != 'chrome': files['nexus/desktop.args'] = '--aurora\n'
    overlay_stage.stage(args.disk, overlay, files)
    machine = [str(a) for a in build.desktop_machine_options(overlay, False, False, False)]
    drive = next(i for i, a in enumerate(machine) if a.startswith('if=none,id=root,file=')); machine[drive] = f'if=none,id=root,file={overlay},format=qcow2'
    display = machine.index('-display'); assert machine[display + 1] == 'sdl'; machine[display + 1] = 'none'
    audio = [str(a) for a in build.desktop_audio_options()]; audio[audio.index('-audiodev') + 1] = 'none,id=snd0'
    test_port = args.qmp_port; pipe = launcher.pipe_name()
    pointer = launcher.launch_arguments(pipe) if mode != 'noswitch' else []      # noswitch: what build.py starts when the pipe cannot be connected
    command = [aurora_vm.QEMU, *build.desktop_cpu_options(False), '-smp', str(build.desktop_cpu_count()), '-m', '2048', *machine, '-name', 'NexusOS - test',
               '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', *audio, *(['-fw_cfg', 'name=opt/nexus/session,string=chrome'] if mode == 'chrome' else []),
               '-serial', f'file:{serial}', '-no-reboot', *pointer, '-qmp', f'tcp:127.0.0.1:{test_port},server=on,wait=off']
    monitors = [a for a in command[:-2] if any(w in a for w in ('tcp:', 'telnet', 'socket,', 'server=', 'port='))]
    check(mode, 'the launcher part of the command line has no network monitor (the only TCP port of this VM is the test\'s own QMP)' if pointer else 'no monitor at all without the switch', not monitors and ('-qmp' not in command[:-2]), monitors)
    (work / 'cmd.json').write_text(json.dumps(command, indent=1))
    proc = subprocess.Popen(command, stdout=(work / 'qemu.log').open('wb'), stderr=subprocess.STDOUT); build.unthrottle(proc.pid)
    switch = None
    if mode != 'noswitch':   # as build.py does, right after Popen: QEMU waits for the client of its monitor pipe
        switch = launcher.PointerSwitch(serial, launcher.PipeChannel(pipe), alive=lambda: proc.poll() is None); switch.start()
        check(mode, 'the switch gets the VM\'s monitor pipe', switch.wait_connected(30), switch.events)
    q = aurora_vm.Qmp(test_port); lock = threading.Lock(); samples = []; stop = threading.Event()

    def cmd(name, arguments=None):
        with lock: return q.cmd(name, arguments)

    def sampler():
        while not stop.is_set():
            try: mice = cmd('query-mice')
            except Exception: break
            current = next((m for m in mice if m.get('current')), None)
            samples.append((time.time(), current['name'] if current else None, bool(current and current['absolute'])))
            stop.wait(0.2)

    threading.Thread(target=sampler, daemon=True).start()
    def text(): return serial.read_bytes().decode('latin1') if serial.exists() else ''
    def wait(pattern, seconds):
        end = time.time() + seconds
        while time.time() < end and proc.poll() is None:
            m = re.search(pattern, text())
            if m: return m
            time.sleep(0.3)
        return None
    def move(x, y): cmd('input-send-event', {'events': [{'type': 'abs', 'data': {'axis': 'x', 'value': min(0x7fff, -(-x * 0x7fff // 1919))}}, {'type': 'abs', 'data': {'axis': 'y', 'value': min(0x7fff, -(-y * 0x7fff // 1079))}}]}); time.sleep(0.15)
    def button(name, down): cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': name, 'down': down}}]}); time.sleep(0.1)
    def key(name, down): cmd('input-send-event', {'device': 'video0', 'events': [{'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': name}}}]}); time.sleep(0.06)
    def shot(label):
        from PIL import Image
        ppm = work / (label + '.ppm'); cmd('screendump', {'filename': str(ppm)})
        with Image.open(ppm) as image: picture = image.convert('RGB')
        picture.save(work / (label + '.png')); ppm.unlink(); return picture
    def box(p, x, y): return [p.getpixel((x + i, y + j)) for i in range(0, 12, 2) for j in range(0, 16, 2)]
    try:
        ready = wait(r'AURORA READY' if mode != 'chrome' else r'DESKTOP READY', 300)
        check(mode, 'the session starts (%s)' % ('Aurora' if mode != 'chrome' else 'the Chrome session'), ready, text()[-300:])
        polled = wait(r'absolute pointer ready', 5); t_ready = time.time()
        check(mode, 'the guest found the USB tablet', polled, '')
        time.sleep(3 if mode != 'chrome' else 25)
        move(700, 500); time.sleep(0.5); a = shot('a'); move(900, 620); time.sleep(0.5); b = shot('b')
        check(mode, 'absolute positions arrive: the cursor is drawn where the pointer was put (700,500 then 900,620)', box(a, 700, 500) != box(b, 700, 500) and box(a, 900, 620) != box(b, 900, 620), '')
        if mode != 'chrome':
            for x, y in ((300, 300), (1500, 800), (960, 540)): move(x, y)
            button('left', True); button('left', False); button('wheel-up', True); button('wheel-up', False)
            key('f4', True); key('f4', False); time.sleep(1.2); launchpad = shot('launchpad'); key('f4', True); key('f4', False); time.sleep(0.8)
            key('ctrl', True); key('spc', True); key('spc', False); key('ctrl', False); time.sleep(1.0); key('esc', True); key('esc', False); time.sleep(0.5)
            check(mode, 'Aurora\'s own keys work as before on the desktop (F4 shows Launchpad)', box(launchpad, 960, 300) != box(a, 960, 300) or launchpad.tobytes() != a.tobytes(), '')
            move(1000, 300); time.sleep(0.5)
        time.sleep(2); stop.set(); time.sleep(0.3)
        log = text(); first = next((t for t, name, absolute in samples if absolute), None)
        after = [s for s in samples if first is not None and s[0] >= first]
        relative = [(round(t - samples[0][0], 1), name) for t, name, absolute in after if not absolute]
        result['modes'][mode] = {'samples': len(samples), 'first_absolute_s': round(first - samples[0][0], 2) if first else None, 'relative_after': relative[:8],
                                 'switch_events': switch.events if switch else None, 'mice': cmd('query-mice')}
        check(mode, 'QEMU\'s active mouse is the absolute tablet from the guest\'s first poll on and never a relative device (%d samples over %.0f s)' % (len(after), after[-1][0] - after[0][0] if after else 0),
              after and not relative and all(name and 'Tablet' in name for _, name, _ in after) and len(after) > 30, relative[:8] or samples[:5])
        check(mode, 'it was the tablet by the time the session was ready (the window is in its seamless mode from the first frame on)', first is not None and first <= t_ready + 1.0, (first, t_ready))
        check(mode, 'no pointer lock was reported and nothing was captured', 'AURORA CONSTRAINT lock on' not in log, re.findall(r'AURORA CONSTRAINT[^\r\n]*', log)[:4])
        if switch:
            check(mode, 'the launcher\'s switch issued nothing but its initial mouse_set to the tablet (%s; %d polls, one pipe connection, no error)' % ([e[1] for e in switch.events], switch.polls),
                  not switch.errors and switch.opens == 1 and switch.is_alive() and len(switch.events) <= 1 and all('-> QEMU HID Tablet' in e[1] and e[1].startswith('no pointer lock') for e in switch.events), (switch.events, switch.error))
            switch.stop(); time.sleep(0.5); current = next((m['name'] for m in cmd('query-mice') if m.get('current')), None)
            check(mode, 'when the launcher lets go (stop) the tablet is the active mouse and the VM runs on', not switch.is_alive() and switch.released and current == 'QEMU HID Tablet' and proc.poll() is None, (current, switch.events))
        check(mode, 'both pointers exist: the tablet and the PS/2 mouse', {'QEMU HID Tablet', 'QEMU PS/2 Mouse'} <= {m['name'] for m in cmd('query-mice')}, cmd('query-mice'))
        kernel = [l for l in log.splitlines() if 'KERNEL_FAULT' in l]; check(mode, 'no kernel fault', not kernel, kernel[:3])
    finally:
        stop.set()
        if switch: switch.stop()
        try: cmd('quit')
        except Exception: pass
        try: proc.wait(30)
        except subprocess.TimeoutExpired: proc.kill(); proc.wait()
        overlay.unlink(missing_ok=True)


try:
    for mode in args.modes.replace('+', ',').split(','):
        if mode: session(mode)
    result['passed'] = all(c['ok'] for c in checks)
finally:
    result['failed'] = [c for c in checks if not c['ok']]
    (WORK / 'result.json').write_text(json.dumps(result, indent=1) + '\n')
print('PASS launcher pointer without a game (%d checks)' % len(checks) if result['passed'] else 'FAIL launcher pointer: %d of %d checks failed' % (len(result['failed']), len(checks)))
sys.exit(0 if result['passed'] else 1)
