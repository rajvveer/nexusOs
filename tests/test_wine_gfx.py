"""Graphics for Windows games under Wine on NexusOS: OpenGL, Vulkan and Direct3D render a known scene, windowed and
fullscreen, in 64-bit and 32-bit programs, in both launcher display modes.

    python -I tests/test_wine_gfx.py WORK --disk PREPARED.img [--mode default|gpu] [--phases gl,vulkan,d3d,fullscreen]
           [--only CASE,...] [--bits 64,32] [--renderer wined3d|dxvk] [--accel auto|whpx|tcg] [--smp 4] [--memory 3072]
           [--qmp-port 4950] [--http-port 9350] [--env NAME=VALUE]... [--stage GUEST/PATH=HOSTFILE]...

PREPARED.img: a desktop disk with Wine (arch/x86_64/wine_install.py), the Mesa userland (gpu_userland.py) and the games
graphics userland (gamegfx_install.py). It is only read: the worktree's Aurora (out/desktop.elf, out/aurora_app.elf),
the runner (out/wine_runner_user.elf), winegfx, nexus-gfx-tool and the test programs are staged into a qcow2 overlay in
WORK (tests/overlay_stage.py), which the VM boots.
--mode: the launcher's display mode (tests/wine_gfx.py): default = virtio-vga, everything rendered on the CPU by Mesa
(llvmpipe, lavapipe); gpu = virtio-vga-gl (build.py --gpu), OpenGL on the host GPU through virgl.
--renderer: what Direct3D 8-11 run on in phase d3d: wined3d (Wine's own, on OpenGL) or dxvk (on Vulkan; the prefix is
switched with "winegfx dxvk" first and back at the end). Default: whatever the prefix has.

Each test program (tests/wine/wg*.c, see wgcommon.h) draws the same scene through one API, reads the pixels back
through that API and checks them ("WG <name> PASS|FAIL ..." lines, each becomes a check here); for every stage it then
holds the picture while this test takes a screendump and checks the same sample points on the screen: at the
window's client area, or over the whole screen (scaled, keeping the aspect ratio) for fullscreen stages; stages that
only clear the frame: the background colour everywhere.
  gl          wggl: WGL pixel formats and contexts, OpenGL 1.1 fixed function, GLSL 1.20 + VBO, drawing to the front
              buffer, a second thread, a 3.3 core profile with a framebuffer object, a resized window, swap interval
  vulkan      wgvk: instance, devices, Win32 surface, swap chain, a pipeline with hand-assembled SPIR-V, resized swap chain
  d3d         wgd3d9 (fixed function, SM2 shaders, render to texture, Reset), wgd3d11 (SM4 shaders, ResizeBuffers) and
              its Direct3D 10 mode, wgddraw (DirectDraw 7 blits + a Direct3D 7 device), wgd3d8, wgd3d12 (device + a frame)
  fullscreen  wgmode: the mode list, ChangeDisplaySettings to 640x480 with a borderless OpenGL window (scaled to the
              screen, menu bar and dock gone), Alt+Enter to a window and back, losing the focus to another application
              and getting it back (Alt+Tab), the desktop as before afterwards; a program that dies in fullscreen (the
              mode and the desktop come back); a borderless OpenGL window at the desktop's size; exclusive fullscreen
              through DirectDraw (SetDisplayMode 640x480 + Flip), Direct3D 9 (800x600 device; another application in
              front: device lost, window minimized, desktop mode back; Alt+Tab back: Reset, fullscreen again) and DXGI
              (Direct3D 11: ResizeTarget + SetFullscreenState 640x480, DXGI's own Alt+Enter to a window and back).
              The focus parts need the Wayland driver to pass the loss of the keyboard on as the loss of the Win32
              foreground (io's PATCH_IO; Wine 10.0 itself does not)
--stage: one more file for the overlay, e.g. another build of the Wayland driver over the disk's
(usr/lib/x86_64-linux-gnu/wine/x86_64-unix/winewayland.so=FILE).
Result: WORK/result.json (every check with its evidence, what each API reported as its renderer), screenshots
WORK/*.png, guest log WORK/serial.log.
"""
from pathlib import Path
import argparse
import json
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import wine_gfx  # noqa: E402

# phase -> [(case, program, window title, extra arguments, [(stage, expectation)], options)]
# expectation: scene (at the window's client area) | clear (background colour there) | fullscreen (the scene over the
# whole screen) | snap (remember the desktop) | same (the desktop as remembered).  options: exit (expected exit status,
# default 0), summary (the program ends with its SUMMARY line, default True)
SCENE = 'scene'; CLEAR = 'clear'; FULL = 'fullscreen'
CASES = {
    'gl': [('gl', 'wggl', 'WG gl', [], [('legacy', SCENE), ('gl21', SCENE), ('front', SCENE), ('core33', SCENE), ('resized', SCENE)], {})],
    'vulkan': [('vk', 'wgvk', 'WG vk', [], [('vulkan', SCENE), ('resized', SCENE)], {})],
    'd3d': [('d3d9', 'wgd3d9', 'WG d3d9', [], [('ff', SCENE), ('shader', SCENE), ('rtt', SCENE), ('resized', SCENE)], {}),
            ('d3d11', 'wgd3d11', 'WG d3d11', [], [('d3d11', SCENE), ('resized', SCENE)], {}),
            ('d3d10', 'wgd3d11', 'WG d3d10', ['--mode', 'd3d10'], [('d3d10', CLEAR)], {}),
            ('ddraw', 'wgddraw', 'WG ddraw', [], [('ddraw', SCENE), ('d3d7', SCENE)], {}),
            ('d3d8', 'wgd3d8', 'WG d3d8', [], [('d3d8', SCENE)], {}),
            ('d3d12', 'wgd3d12', 'WG d3d12', [], [('d3d12', CLEAR)], {})],
    'fullscreen': [
        ('mode', 'wgmode', 'WG mode', ['--size', '640x480'],
         [('desktop', 'snap'), ('mode', FULL), ('toggled', SCENE), ('again', FULL), ('refocus', FULL), ('restored', 'same')], {}),
        ('modecrash', 'wgmode', 'WG mode', ['--mode', 'crash', '--size', '800x600'], [('crash', FULL)], {'exit': '3', 'summary': False}),
        ('modeafter', 'wgmode', 'WG mode', ['--mode', 'report'], [('after', 'same')], {}),
        ('glfull', 'wggl', 'WG gl', ['--fullscreen', '--size', 'native'], [('legacy', FULL), ('gl21', FULL), ('front', FULL), ('core33', FULL)], {}),
        ('ddrawfull', 'wgddraw', 'WG ddraw', ['--fullscreen', '--size', '640x480'], [('fullscreen', FULL)], {}),
        ('d3d9full', 'wgd3d9', 'WG d3d9', ['--fullscreen', '--size', '800x600'], [('fullscreen', FULL), ('shader', FULL), ('rtt', FULL), ('refocus', FULL)], {}),
        ('dxgifull', 'wgd3d11', 'WG d3d11', ['--fullscreen', '--size', '640x480'], [('fullscreen', FULL), ('toggled', SCENE), ('again', FULL)], {}),
        ('desktopafter', 'wgmode', 'WG mode', ['--mode', 'report'], [('after', 'same')], {})],
}

ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path)
ap.add_argument('--disk', type=Path, required=True, help='prepared desktop disk (read only; booted through an overlay)')
ap.add_argument('--mode', default='default', choices=('default', 'gpu', 'venus'))
ap.add_argument('--phases', default='gl,vulkan,d3d,fullscreen')
ap.add_argument('--only', default='', help='comma-separated case names (gl, vk, d3d9, d3d11, d3d10, ddraw, d3d8, d3d12, mode, ...)')
ap.add_argument('--bits', default='64,32')
ap.add_argument('--renderer', default='', choices=('', 'wined3d', 'dxvk'))
ap.add_argument('--accel', default='auto', choices=('auto', 'whpx', 'tcg'))
ap.add_argument('--smp', type=int, default=4); ap.add_argument('--memory', default='3072')
ap.add_argument('--qmp-port', type=int, default=4950); ap.add_argument('--http-port', type=int, default=9350)
ap.add_argument('--winedebug', default='err+all,fixme-all')
ap.add_argument('--env', action='append', default=[], help='NAME=VALUE for the guest programs (repeatable)')
ap.add_argument('--stage', action='append', default=[], help='GUEST/PATH=HOSTFILE: one more file for the overlay (repeatable)')
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
PHASES = args.phases.split(','); BITS = [int(b) for b in args.bits.split(',')]; ONLY = set(filter(None, args.only.split(',')))
OUT = wine_gfx.OUT
SCREEN = (1920, 1080)
started = time.time()
checks = []
result = {'test': 'wine_gfx', 'mode': args.mode, 'renderer': args.renderer or 'prefix default', 'passed': False, 'phases': PHASES, 'bits': BITS, 'info': {}, 'checks': checks}
DXVK_LINE = re.compile(r'(?:info|warn|err):  \S')   # DXVK's log lines on stderr
desktop = {}   # the desktop as it was ('snap' stages)


def check(phase, name, ok, detail=''):
    checks.append({'phase': phase, 'check': name, 'ok': bool(ok), 'detail': str(detail)[:1200]})
    print('%s %-7s %s%s' % ('PASS' if ok else 'FAIL', phase, name, '' if ok else '  (%s)' % str(detail)[:400]), flush=True)
    return bool(ok)


def cases():
    """(phase, tag, program file, window title, extra arguments, stages, options) of every selected case and bitness."""
    for phase in PHASES:
        for case, program, title, extra, stages, options in CASES[phase]:
            if ONLY and case not in ONLY: continue
            extra = ['%dx%d' % SCREEN if a == 'native' else a for a in extra]
            for bits in BITS: yield phase, '%s_%d' % (case, bits), '%s%d.exe' % (program, bits), title, extra, stages, options


def guest_script():
    s = wine_gfx.Script(args.http_port, env=(('WINEDEBUG', args.winedebug), *[tuple(e.split('=', 1)) for e in args.env]))
    s.prefix()
    if args.renderer: s.run('renderer', 600, wine_gfx.WINEGFX, args.renderer); s.run('gfxstatus', 120, wine_gfx.WINEGFX, 'status')
    if args.renderer == 'dxvk':   # Direct3D 12 (Wine's vkd3d) needs Wine's dxgi: those programs get the per-program setting
        for bits in BITS: s.run('gfxapp%d' % bits, 300, wine_gfx.WINEGFX, 'app', 'wgd3d12%d.exe' % bits, 'wined3d')
    for phase, tag, program, title, extra, stages, options in cases():
        s.cmd('mark', 'CASE ' + tag)
        s.staged(tag, [name for name, _ in stages], 240, wine_gfx.WINE, '/home/nexus/wg/' + program, *extra)
    if args.renderer == 'dxvk':   # and back: the prefix must be on wined3d again
        for bits in BITS: s.run('gfxappreset%d' % bits, 300, wine_gfx.WINEGFX, 'app', 'wgd3d12%d.exe' % bits, 'default')
        s.run('gfxback', 600, wine_gfx.WINEGFX, 'wined3d')
        s.run('back', 300, wine_gfx.WINE, '/home/nexus/wg/wgd3d9%d.exe' % BITS[0])
    s.finish()
    return s.text()


def desktop_points(picture):
    """Samples of the desktop: a grid below the menu bar, and the menu bar's middle row up to its clock (which changes)."""
    points = [(x, y) for x in range(24, picture.width, 48) for y in range(36, picture.height, 24)] + [(x, 14) for x in range(8, picture.width - 140, 4)]
    return {p: picture.getpixel(p) for p in points}


def before_stage(c, tag, stage, begin, program='wg'):
    """What the host has to do before a stage shows up: keys and focus changes the program waits for."""
    vm = c.vm
    def waits(text, seconds=60):
        end = time.time() + seconds
        while time.time() < end and vm.proc.poll() is None:
            if re.search(r'WR %s\| WG \S+ %s' % (re.escape(tag), text), c.log()[begin:]): return True
            time.sleep(0.2)
        return False
    if stage in ('toggled', 'again'):
        if waits('WAITKEY alt-enter n=%d' % (1 if stage == 'toggled' else 2)): time.sleep(0.5); vm.alt('ret')
    elif stage == 'refocus':
        if not waits('WAITFOCUS lose'): return
        mark = len(c.log()); time.sleep(0.5)
        # A fullscreen Windows program is a game for Aurora: it gets Ctrl+Space itself (crouch + jump), so Spotlight does
        # not open over it (desktop.c game_keys). The user's way out is Super+D (show the desktop), then anything.
        vm.key('meta_l', True); vm.tap('d'); vm.key('meta_l', False); time.sleep(1.0)
        vm.ctrl('spc'); time.sleep(1.2); vm.type('calculator'); time.sleep(1.0); vm.tap('ret')   # another application takes the focus
        calculator = c.window('Calculator', 30, after=mark)
        check('fullscreen', '%s: refocus: another application (Calculator) opens over the fullscreen program' % tag, calculator, c.all(r'AURORA (?:WINDOW|LAUNCH)[^\n]*', after=mark)[-3:])
        # A program whose renderer keeps the device (DXVK) may sit in Present for as long as its window is hidden, and then
        # says nothing before it is shown again: after ten quiet seconds it is brought back all the same.
        waits('WAITFOCUS gain', 10)
        time.sleep(1.0); vm.alt('f4'); time.sleep(1.5)   # close it; then Alt+Tab back to the (minimized) program
        for _ in range(4):
            mark = len(c.log()); vm.key('alt', True); vm.tap('tab'); time.sleep(0.8); vm.key('alt', False)
            switched = c.wait(r'AURORA SWITCHED app=(\S+)', 10, mark)
            if switched and switched.group(1).startswith(program): break


def gate_stage(c, phase, tag, title, stage, expect, program='wg'):
    """The program holds stage `stage`: its picture must be on the screen."""
    vm = c.vm; begin = c.log().rfind('WR START tag=%s ' % tag); ready = paused = None; end = time.time() + 150
    if begin >= 0: before_stage(c, tag, stage, begin, program)
    while begin >= 0 and not ready and not paused and vm.proc.poll() is None:
        text = c.log()[begin:]
        for m in re.finditer(wine_gfx.READY, text):
            if m.group(2) == stage: ready = m
        paused = re.search(r'WR %s\| WG \S+ PAUSE stage=%s\b' % (re.escape(tag), re.escape(stage)), text)
        if ready or paused or time.time() > end or re.search(r'WR END tag=%s |WR %s\| WG \S+ SUMMARY ' % (re.escape(tag), re.escape(tag)), text): break
        time.sleep(0.2)
    if not check(phase, '%s: stage %s is reached and held for the screendump' % (tag, stage), ready or paused,
                 [line for line in c.log()[begin:].splitlines() if 'WR %s|' % tag in line][-6:] if begin >= 0 else 'not started'): return
    vm.park(); time.sleep(1.5 if expect in (SCENE, CLEAR) else 2.5)
    picture = c.shot('%s-%s' % (tag, stage))
    if not check(phase, '%s: %s: screendump taken' % (tag, stage), picture is not None, ''): return
    if expect == 'snap':
        desktop['points'] = desktop_points(picture); return
    if expect == 'same':
        if not check(phase, '%s: %s: a picture of the desktop was taken before' % (tag, stage), 'points' in desktop, ''): return
        now = desktop_points(picture); wrong = [(p, now[p], v) for p, v in desktop['points'].items() if any(abs(a - b) > 12 for a, b in zip(now[p], v))]
        check(phase, '%s: %s: the desktop is as before (menu bar, dock, wallpaper; %d of %d sample points differ)' % (tag, stage, len(wrong), len(now)),
              len(wrong) <= len(now) // 100, wrong[:8])
        return
    cx, cy, w, h = (int(ready.group(i)) for i in (4, 5, 6, 7))
    if expect == FULL:   # over the whole screen: scaled by the same factor in both directions, centred
        scale = min(picture.width / w, picture.height / h); sw, sh = round(w * scale), round(h * scale); left, top = (picture.width - sw) // 2, (picture.height - sh) // 2
        ok, wrong = wine_gfx.scene_on_screen(picture, left, top, sw, sh)
        stretched = not ok and wine_gfx.scene_on_screen(picture, 0, 0, picture.width, picture.height)[0]
        unscaled = None if ok else wine_gfx.find_scene(picture, w, h)
        check(phase, '%s: %s: the %dx%d scene fills the screen (%dx%d at %d,%d of %dx%d)' % (tag, stage, w, h, sw, sh, left, top, picture.width, picture.height), ok,
              'wrong=%s stretched over the whole screen=%s unscaled at=%s' % (wrong[:6], stretched, unscaled))
        bars = [picture.getpixel(p) for p in ((2, picture.height // 2), (picture.width - 3, picture.height // 2), (picture.width // 2, 2), (picture.width // 2, picture.height - 3))]
        edge = (0, 64, 128) if (sw, sh) == picture.size else None   # the scene's background reaches the edges, else black bars on two sides
        check(phase, '%s: %s: nothing of the desktop shows around it (menu bar and dock hidden)' % (tag, stage),
              all(all(abs(a - b) <= 8 for a, b in zip(p, (0, 64, 128))) or max(p) <= 8 for p in bars) and (not edge or all(all(abs(a - b) <= 8 for a, b in zip(p, edge)) for p in bars)), bars)
        return
    win = c.window(re.escape(title), 30, after=begin)
    if not check(phase, '%s: %s: the compositor reported the window (%s)' % (tag, stage, title), win, c.all(r'AURORA (?:WINDOW|TITLE)[^\n]*', after=begin)[-4:]): return
    left, top = win[2] + cx, win[3] + cy
    if expect == CLEAR:
        points = [(left + int(fx * (w - 1)), top + int(fy * (h - 1))) for fx in (0.02, 0.5, 0.98) for fy in (0.03, 0.5, 0.97)]
        got = [picture.getpixel(p) if 0 <= p[0] < picture.width and 0 <= p[1] < picture.height else None for p in points]
        check(phase, '%s: %s: the cleared frame is on the screen at the window\'s client area (%dx%d)' % (tag, stage, w, h),
              all(g and all(abs(a - b) <= 6 for a, b in zip(g, (0, 64, 128))) for g in got), 'window=%s client=%d,%d got=%s' % (win, cx, cy, got))
        return
    ok, wrong = wine_gfx.scene_on_screen(picture, left, top, w, h)
    found = None if ok else wine_gfx.find_scene(picture, w, h)
    if not ok and found: ok, wrong = True, 'at %s instead of %s' % (found, (left, top))   # a window the compositor placed elsewhere since (fullscreen toggles)
    check(phase, '%s: %s: the scene is on the screen at the window\'s client area (%dx%d)' % (tag, stage, w, h), ok,
          'window=%s client=%d,%d wrong=%s scene found at %s' % (win, cx, cy, wrong, found))


servers = vm = None
try:
    t0 = time.time()
    selected = list(cases())
    programs = wine_gfx.build_programs(WORK / 'bin', {program[:-6] for _, _, program, _, _, _, _ in selected})
    script = guest_script(); (WORK / 'gfx-test.script').write_text(script)
    files = {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'usr/bin/nexus-wine-runner': OUT / 'wine_runner_user.elf',
             'nexus/gfx-test.script': script, 'nexus/desktop.args': '--aurora\n/usr/bin/nexus-wine-runner\n/nexus/gfx-test.script\n',
             'usr/bin/nexus-gfx-tool': wine_gfx.build_guest_tool(WORK / 'bin'), **wine_gfx.ALLOW_SHOTS}
    if (OUT / 'winegfx_user.elf').is_file(): files['usr/bin/winegfx'] = OUT / 'winegfx_user.elf'   # the tree's build over the disk's
    for name, path in programs.items(): files['home/nexus/wg/' + name] = path
    for item in args.stage: guest, host = item.split('=', 1); files[guest.lstrip('/')] = Path(host); result.setdefault('staged', []).append(item)
    servers = wine_gfx.Host(args.http_port, WORK / 'uploads')
    vm = wine_gfx.GfxVm(WORK, args.disk, args.qmp_port, files=files, mode=args.mode, accel=args.accel, smp=args.smp, memory=args.memory, host=servers,
                        width=SCREEN[0], height=SCREEN[1])
    result['accel'] = vm.accel; result['prepare_seconds'] = round(time.time() - t0, 1)
    c = wine_gfx.Conductor(vm)
    gates = {}
    for phase, tag, program, title, extra, stages, options in selected:
        for stage, expect in stages: gates['%s-%s' % (tag, stage)] = (phase, tag, title, stage, expect, program[:-4])
    handled = set(); deadline = time.time() + 5400
    vm.wait(r'AURORA READY', seconds=300)
    while time.time() < deadline:
        log = vm.text()
        for m in re.finditer(r'\[64\] WR GATE WAIT (\S+)\n', log):   # whole lines only: a line the guest is still writing is no gate name yet
            name = m.group(1)
            if name in handled: continue
            handled.add(name); c.mark = m.end(); print('-- gate', name, flush=True)
            if name != 'finish':
                try: gate_stage(c, *gates[name])
                except Exception as error: check(gates.get(name, ('run',))[0], 'gate %s' % name, False, repr(error))
            else: servers.finish()
            servers.open_gate(name)
        if re.search(r'\[64\] WR DONE failures=\d+', log) or vm.proc.poll() is not None: break
        time.sleep(0.3)
    log = vm.text()
    done = re.search(r'\[64\] WR DONE failures=(\d+)', log)
    check('run', 'guest script finished', done, log[-400:])

    def end(tag):
        m = re.search(r'\[64\] WR END tag=%s status=(\S+) ms=(\d+)' % re.escape(tag), log); return (m.group(1), int(m.group(2))) if m else (None, None)

    def output(tag): return re.findall(r'\[64\] WR %s\| ([^\r\n]*)' % re.escape(tag), log)
    status, ms = end('boot'); result['wineboot_seconds'] = round((ms or 0) / 1000, 1)
    check('prefix', 'wineboot --init (%.0f s)' % ((ms or 0) / 1000), status == '0', status)
    if args.renderer:
        check('prefix', 'winegfx %s switches the prefix' % args.renderer, end('renderer')[0] == '0', output('renderer')[-6:])
        result['winegfx_status'] = output('gfxstatus')
        check('prefix', 'winegfx status reports the renderer (%s)' % args.renderer, end('gfxstatus')[0] == '0' and any('WINEGFX renderer=%s ' % args.renderer in l for l in output('gfxstatus')),
              output('gfxstatus')[-6:])
    if args.renderer == 'dxvk':
        for bits in BITS: check('prefix', 'winegfx app wgd3d12%d.exe wined3d (per-program renderer)' % bits, end('gfxapp%d' % bits)[0] == '0', output('gfxapp%d' % bits)[-4:])
        check('prefix', 'winegfx wined3d switches the prefix back', end('gfxback')[0] == '0' and any('WINEGFX renderer=wined3d ' in l for l in output('gfxback')), output('gfxback')[-6:])
        back = output('back')
        check('prefix', 'after switching back Direct3D 9 runs on wined3d again (no DXVK in the process, all checks pass)',
              end('back')[0] == '0' and not any(DXVK_LINE.match(l) for l in back) and any(' SUMMARY ' in l and ' fail=0 ' in l for l in back), back[-6:])
    for phase, tag, program, title, extra, stages, options in selected:
        lines = output(tag); info = {}
        for line in lines:
            m = re.match(r'WG \S+ (PASS|FAIL|SKIP) (.*)', line)
            if m and m.group(1) != 'SKIP': check(phase, '%s: %s' % (tag, m.group(2)[:150]), m.group(1) == 'PASS', m.group(2))
            if m and m.group(1) == 'SKIP': result.setdefault('skipped', []).append('%s: %s' % (tag, m.group(2)))
            m = re.match(r'WG \S+ INFO (.*)', line)
            if m:
                for key, quoted, plain in re.findall(r'([\w-]+)=(?:"([^"]*)"|(\S+))', m.group(1)): info[key] = quoted or plain
        result['info'][tag] = info
        if options.get('summary', True):
            summary = next((re.match(r'WG \S+ SUMMARY bits=(\d+) pass=(\d+) fail=(\d+) skip=(\d+)', l) for l in lines if ' SUMMARY ' in l), None)
            check(phase, '%s: the program finished its checks (%s)' % (tag, summary.group(0) if summary else 'no SUMMARY line'), summary and summary.group(3) == '0',
                  [l for l in lines if 'WG ' not in l][-8:])
        wanted_exit = options.get('exit', '0')
        check(phase, '%s: exit status %s' % (tag, wanted_exit), end(tag)[0] == wanted_exit, end(tag))
        if tag.startswith(('d3d9full', 'dxgifull')) and args.renderer != 'dxvk':
            # wgd3d9 / wgd3d11 accept a renderer that keeps the device without the focus and a DXGI that leaves Alt+Enter
            # to the program (DXVK does both); Wine's own Direct3D and DXGI must do it the way Windows does
            own = [l for l in lines if 'the device stays operational without the focus' in l or 'DXGI left Alt+Enter to the program' in l]
            check(phase, '%s: focus loss and Alt+Enter are handled by Direct3D / DXGI itself, as on Windows' % tag, not own, own[:3])
        if tag.startswith(('modeafter', 'desktopafter')):   # after a program died in fullscreen / after exclusive fullscreen: the desktop's mode is back
            check(phase, '%s: the display mode is the desktop\'s again (%dx%d)' % (tag, *SCREEN), info.get('current') == '%dx%d' % SCREEN and info.get('metrics') == '%dx%d' % SCREEN, info)
        if phase == 'd3d':   # which implementation rendered: DXVK logs to stderr ("info:  Game: ...")
            dxvk = any(DXVK_LINE.match(l) for l in lines); wanted = args.renderer == 'dxvk' and tag.split('_')[0] in ('d3d8', 'd3d9', 'd3d10', 'd3d11')
            info['implementation'] = 'dxvk' if dxvk else 'vkd3d' if tag.startswith('d3d12') else 'wined3d'
            if args.renderer: check(phase, '%s: rendered by %s' % (tag, 'DXVK' if wanted else 'Wine\'s own Direct3D'), dxvk == wanted, [l for l in lines if DXVK_LINE.match(l)][:3])
        result.setdefault('wine_errors', {})[tag] = [l for l in lines if re.search(r':err:|Unhandled exception|page fault', l)][:40]
    m = re.search(r'WR PROCWAIT text=\.exe remaining=(\d+)', log)
    check('cleanup', 'no Windows process remains once the programs ended', m and m.group(1) == '0', re.findall(r'WR procs\| [^\n]*', log)[:10])
    result['user_faults'] = [line for line in log.splitlines() if 'USER_FAULT' in line or 'FAULT_IMAGE' in line][:20]
    kernel = [line for line in log.splitlines() if 'KERNEL_FAULT' in line or '!KR:' in line]
    check('run', 'no kernel fault', not kernel, kernel[:5])
    result['dmabuf'] = len(re.findall(r'AURORA DMABUF \d+x\d+', log))
    result['passed'] = all(item['ok'] for item in checks)
finally:
    if vm: vm.close()
    if servers: servers.close()
    result['seconds'] = round(time.time() - started, 1)
    result['failed'] = [item for item in checks if not item['ok']]
    (WORK / 'result.json').write_text(json.dumps(result, indent=1) + '\n')
print('PASS Windows graphics (%s, %d checks)' % (args.mode, len(checks)) if result['passed']
      else 'FAIL Windows graphics (%s): %d of %d checks failed' % (args.mode, len(result['failed']), len(checks)))
sys.exit(0 if result['passed'] else 1)
