"""Frame rates of Windows 3D programs under Wine on NexusOS: what the program counts, and what reaches the screen.

    python -I tests/test_wine_gfx_bench.py WORK --disk PREPARED.img [--mode default|gpu] [--paths gl,glcore,d3d9,d3d11,dxvk9,dxvk11]
           [--scenes tri,fill,flat] [--sizes 640x480,1024x768,1920x1080] [--bits 64,32] [--vsync 0,1] [--seconds 12]
           [--set quick|table|full] [--min-flat 55] [--stage GUEST/PATH=HOSTFILE]... [--qmp-port 4952] [--http-port 9352]

PREPARED.img as for tests/test_wine_gfx.py (read only, booted through an overlay); Aurora runs with --stats.
One run = one program (tests/wine/wg*.c --bench SCENE --size WxH --seconds N --vsync V) drawing a benchmark scene:
  tri   300 rotating cubes = 3600 lit, textured triangles, half of them alpha-blended, depth tested
  fill  12 blended, textured layers over the whole window (fill rate)
  flat  only a clear whose colour changes every frame (the cost of getting a frame to the screen; OpenGL only)
in a window (640x480, 1024x768) or borderless over the whole 1920x1080 screen, through one path:
  gl / glcore   OpenGL fixed function / 3.3 core (llvmpipe with the default launcher, virgl with --gpu)
  d3d9 / d3d11  Direct3D 9 fixed function / Direct3D 11 shaders on wined3d (OpenGL)
  dxvk9 / dxvk11  the same programs with the prefix switched to DXVK (Vulkan: lavapipe, the CPU, in both launcher modes)
Measured per run:
  program   frames / seconds as the program counts them (after one second of warm-up): "WG .. BENCH" line
  presented frames Aurora painted and presented per second during the run (AURORA STATS lines that lie inside it):
            what reaches the screen. The display runs at 60 Hz, so this is at most about 60 whatever the program does
  counter   the frame counter the program draws in its corner, read from two screendumps: the frames whose number was
            seen on the screen, per second. It must agree with the program's rate (the frames really are shown)
  compositor  Aurora's cost per presented frame: copying the client's buffer, painting, presenting (microseconds), and
            the megabytes copied per second
--vsync 1: the program waits for the display (swap interval 1 / D3DPRESENT_INTERVAL_ONE); 0: it runs free.
--set: quick = one size per path (a smoke test); table = every path, scene and size in 64-bit and the tri scene in
32-bit, free-running, plus the vsync and flat rows (the documented table); full = everything given by the options.
Checks: every run ends with a result and no error; the counter advances on the screen; the flat scene presented at
1920x1080 reaches --min-flat frames a second. The numbers themselves are the result: WORK/result.json, WORK/table.txt.
"""
from pathlib import Path
import argparse
import json
import re
import statistics
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import wine_gfx  # noqa: E402

PATHS = {   # name -> (program, extra arguments, Direct3D on DXVK, scenes it has)
    'gl': ('wggl', [], False, ('tri', 'fill', 'flat')), 'glcore': ('wggl', ['--mode', 'core'], False, ('tri', 'fill', 'flat')),
    'd3d9': ('wgd3d9', [], False, ('tri', 'fill')), 'd3d11': ('wgd3d11', [], False, ('tri', 'fill')),
    'dxvk9': ('wgd3d9', [], True, ('tri', 'fill')), 'dxvk11': ('wgd3d11', [], True, ('tri', 'fill')),
}
ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path)
ap.add_argument('--disk', type=Path, required=True)
ap.add_argument('--mode', default='default', choices=('default', 'gpu'))
ap.add_argument('--paths', default='gl,glcore,d3d9,d3d11,dxvk9,dxvk11'); ap.add_argument('--scenes', default='tri,fill,flat')
ap.add_argument('--sizes', default='640x480,1024x768,1920x1080'); ap.add_argument('--bits', default='64,32'); ap.add_argument('--vsync', default='0,1')
ap.add_argument('--seconds', type=int, default=12); ap.add_argument('--set', default='table', choices=('quick', 'table', 'full'))
ap.add_argument('--min-flat', type=float, default=55.0, help='presented frames a second the flat scene must reach at 1920x1080')
ap.add_argument('--accel', default='auto', choices=('auto', 'whpx', 'tcg'))
ap.add_argument('--smp', type=int, default=4); ap.add_argument('--memory', default='3072')
ap.add_argument('--qmp-port', type=int, default=4952); ap.add_argument('--http-port', type=int, default=9352)
ap.add_argument('--env', action='append', default=[]); ap.add_argument('--stage', action='append', default=[])
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
OUT = wine_gfx.OUT; SCREEN = (1920, 1080)
started = time.time(); checks = []; rows = []
result = {'test': 'wine_gfx_bench', 'mode': args.mode, 'set': args.set, 'seconds': args.seconds, 'passed': False, 'rows': rows, 'checks': checks}


def check(name, ok, detail=''):
    checks.append({'check': name, 'ok': bool(ok), 'detail': str(detail)[:1000]})
    print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:400]), flush=True)
    return bool(ok)


def runs():
    """(path, scene, (w, h), bits, vsync) of every run of the chosen set, wined3d paths first (one prefix switch)."""
    paths = [p for p in args.paths.split(',') if p]; scenes = args.scenes.split(','); bits = [int(b) for b in args.bits.split(',')]
    sizes = [tuple(int(v) for v in s.split('x')) for s in args.sizes.split(',')]; vsyncs = [int(v) for v in args.vsync.split(',')]
    chosen = []
    for path in sorted(paths, key=lambda p: PATHS[p][2]):
        for scene in scenes:
            if scene not in PATHS[path][3]: continue
            for size in sizes:
                for b in bits:
                    for v in vsyncs:
                        if args.set == 'quick' and not (size == sizes[0] and b == bits[0] and v == 0 and scene == 'tri'): continue
                        if args.set == 'table':
                            free = v == 0 and scene != 'flat' and (b == 64 or scene == 'tri')   # every path, scene and size; 32-bit: tri
                            paced = v == 1 and b == 64 and path in ('gl', 'd3d9', 'dxvk9') and scene == 'tri'   # waiting for the display
                            flat = scene == 'flat' and path == 'gl' and b == 64   # the cost of a frame alone, free and paced
                            if not (free or paced or flat): continue
                        chosen.append((path, scene, size, b, v))
    return chosen


def tag_of(path, scene, size, bits, vsync): return '%s-%s-%dx%d-%d-v%d' % (path, scene, size[0], size[1], bits, vsync)


def guest_script(chosen):
    s = wine_gfx.Script(args.http_port, env=(('WINEDEBUG', 'err+all,fixme-all'), *[tuple(e.split('=', 1)) for e in args.env]))
    s.prefix(); switched = False
    for path, scene, size, bits, vsync in chosen:
        program, extra, dxvk, _ = PATHS[path]
        if dxvk and not switched: s.run('todxvk', 600, wine_gfx.WINEGFX, 'dxvk'); switched = True
        tag = tag_of(path, scene, size, bits, vsync); s.cmd('mark', 'CASE ' + tag)
        s.staged(tag, ['bench'], args.seconds + 150, wine_gfx.WINE, '/home/nexus/wg/%s%d.exe' % (program, bits), '--bench', scene, '--size', '%dx%d' % size,
                 '--seconds', str(args.seconds), '--vsync', str(vsync), *extra, *(['--fullscreen'] if size == SCREEN else []))
    if switched: s.run('towined3d', 600, wine_gfx.WINEGFX, 'wined3d')
    s.finish()
    return s.text()


STATS = re.compile(r'AURORA STATS window_ms=(\d+) cpu_ms=(\d+) stage_us=(\d+)/(\d+)/(\d+) commit_to_paint_us=(\d+) frame_to_commit_us=(\d+) paints=(\d+) avg_paint_us=(\d+) '
                   r'max_paint_us=(\d+) drawn_mpx=([\d.]+) present_mb=([\d.]+) cursor_only=(\d+) commits=(\d+) avg_copy_us=(\d+) copy_mb=([\d.]+)')


def gate_bench(c, run):
    """The program is benchmarking: read its counter from the screen twice, wait for its result, take Aurora's numbers."""
    path, scene, size, bits, vsync = run; tag = tag_of(*run); vm = c.vm; row = {'path': path, 'scene': scene, 'size': '%dx%d' % size, 'bits': bits, 'vsync': vsync}
    rows.append(row)
    begin = c.log().rfind('WR START tag=%s ' % tag); ready = None; end = time.time() + 150
    while begin >= 0 and vm.proc.poll() is None and time.time() < end:
        text = c.log()[begin:]
        ready = next((m for m in re.finditer(wine_gfx.READY, text) if m.group(2) == 'bench'), None)
        if ready or re.search(r'WR END tag=%s ' % re.escape(tag), text): break
        time.sleep(0.2)
    if not check('%s: the benchmark started' % tag, ready, [l for l in c.log()[begin:].splitlines() if 'WR %s|' % tag in l][-5:] if begin >= 0 else 'not started'): return
    at_ready = begin + ready.end(); cx, cy = int(ready.group(4)), int(ready.group(5))
    left, top = 0, 0
    if size != SCREEN:
        win = c.window(r'WG [^\r\n]*?', 20, after=begin)
        if win: left, top = win[2] + cx, win[3] + cy
    vm.park(); time.sleep(2.0); seen = []
    for attempt in range(7):   # two readable counters, about three seconds apart
        t0 = time.time(); picture = c.shot('%s-%d' % (tag, attempt)); t1 = time.time()
        value = wine_gfx.counter_on_screen(picture, left, top) if picture is not None else None
        if value is not None: seen.append(((t0 + t1) / 2, value))
        if len(seen) == 2: break
        time.sleep(3.0 if seen else 0.5)
    for name in WORK.glob(tag + '-*.png'):
        if not name.name.endswith('-0.png'): name.unlink()   # one picture per run is kept
    bench = c.wait(r'WR %s\| WG \S+ BENCH scene=(\S+) size=(\d+)x(\d+) vsync=(\d) frames=(\d+) seconds=([\d.]+) fps=([\d.]+)([^\r\n]*)' % re.escape(tag), args.seconds + 120, begin)
    if not check('%s: the benchmark reported its frame rate' % tag, bench, [l for l in c.log()[begin:].splitlines() if 'WR %s|' % tag in l][-5:]): return
    row.update(program_fps=float(bench.group(7)), frames=int(bench.group(5)), measured_seconds=float(bench.group(6)), drawn_size='%sx%s' % (bench.group(2), bench.group(3)))
    renderer = re.search(r'renderer="([^"]*)"', bench.group(8)); row['renderer'] = renderer.group(1) if renderer else ''
    # Aurora's 5 s windows that lie inside the run. The program's lines reach the log later than Aurora's own (they pass
    # through Wine and the runner's pipe), never earlier: a window reported before the BENCH line ended before the run
    # did, and the last such window began after the run's first seconds (a run lasts 13 s). After the READY line the
    # first window may have begun before the run; the later ones are inside.
    windows = list(STATS.finditer(c.log(), begin, begin + bench.start()))
    inside = [m for m in windows if m.start() >= at_ready][1:]
    if windows and windows[-1] not in inside: inside.append(windows[-1])
    if inside:
        ms = sum(int(m.group(1)) for m in inside); paints = sum(int(m.group(8)) for m in inside); commits = sum(int(m.group(14)) for m in inside)
        row.update(presented_fps=round(paints * 1000 / ms, 1), commits_per_second=round(commits * 1000 / ms, 1), stats_ms=ms,
                   aurora_cpu_percent=round(100 * sum(int(m.group(2)) for m in inside) / ms, 1),
                   stage_us=[round(statistics.mean(int(m.group(i)) for m in inside)) for i in (3, 4, 5)],
                   paint_us=round(statistics.mean(int(m.group(9)) for m in inside)), copy_us=round(statistics.mean(int(m.group(15)) for m in inside)),
                   copy_mb_per_second=round(sum(float(m.group(16)) for m in inside) * 1000 / ms, 1), present_mb_per_second=round(sum(float(m.group(12)) for m in inside) * 1000 / ms, 1))
    check('%s: Aurora reported what it presented meanwhile' % tag, inside, 'no AURORA STATS line inside the run')
    if len(seen) == 2:
        (ta, a), (tb, b) = seen; frames = (b - a) % 65536; row['counter_fps'] = round(frames / (tb - ta), 1); row['counter'] = [a, b, round(tb - ta, 2)]
    check('%s: the frame counter on the screen advances (%s)' % (tag, row.get('counter')), len(seen) == 2 and row['counter'][0] != row['counter'][1], seen)


def table():
    lines = ['%-7s %-5s %-9s %2s %1s %9s %9s %8s %8s %7s %7s %6s  %s' % ('path', 'scene', 'size', 'b', 'v', 'program', 'presented', 'counter', 'commits', 'copy_us', 'paint_us', 'cpu%', 'renderer')]
    for r in rows:
        lines.append('%-7s %-5s %-9s %2d %1d %9s %9s %8s %8s %7s %7s %6s  %s' % (
            r['path'], r['scene'], r['size'], r['bits'], r['vsync'], r.get('program_fps', '-'), r.get('presented_fps', '-'), r.get('counter_fps', '-'), r.get('commits_per_second', '-'),
            r.get('copy_us', '-'), r.get('paint_us', '-'), r.get('aurora_cpu_percent', '-'), r.get('renderer', '')[:44]))
    return '\n'.join(lines) + '\n'


servers = vm = None
try:
    chosen = runs(); result['runs'] = len(chosen)
    programs = wine_gfx.build_programs(WORK / 'bin', {PATHS[p][0] for p, *_ in chosen})
    script = guest_script(chosen); (WORK / 'bench.script').write_text(script)
    files = {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'usr/bin/nexus-wine-runner': OUT / 'wine_runner_user.elf',
             'nexus/bench.script': script, 'nexus/desktop.args': '--aurora\n--stats\n/usr/bin/nexus-wine-runner\n/nexus/bench.script\n',
             'usr/bin/nexus-gfx-tool': wine_gfx.build_guest_tool(WORK / 'bin'), **wine_gfx.ALLOW_SHOTS}
    if (OUT / 'winegfx_user.elf').is_file(): files['usr/bin/winegfx'] = OUT / 'winegfx_user.elf'
    for name, path in programs.items(): files['home/nexus/wg/' + name] = path
    for item in args.stage: guest, host = item.split('=', 1); files[guest.lstrip('/')] = Path(host); result.setdefault('staged', []).append(item)
    servers = wine_gfx.Host(args.http_port, WORK / 'uploads')
    vm = wine_gfx.GfxVm(WORK, args.disk, args.qmp_port, files=files, mode=args.mode, accel=args.accel, smp=args.smp, memory=args.memory, host=servers,
                        width=SCREEN[0], height=SCREEN[1])
    result['accel'] = vm.accel
    c = wine_gfx.Conductor(vm); gates = {tag_of(*run) + '-bench': run for run in chosen}
    handled = set(); deadline = time.time() + 600 + len(chosen) * (args.seconds + 60)
    vm.wait(r'AURORA READY', seconds=300)
    while time.time() < deadline:
        log = vm.text()
        for m in re.finditer(r'\[64\] WR GATE WAIT (\S+)\n', log):   # whole lines only: a line the guest is still writing is no gate name yet
            name = m.group(1)
            if name in handled: continue
            handled.add(name); c.mark = m.end(); print('-- gate', name, flush=True)
            if name != 'finish':
                try: gate_bench(c, gates[name]); print(table().splitlines()[-1], flush=True)
                except Exception as error: check('gate %s' % name, False, repr(error))
            else: servers.finish()
            servers.open_gate(name)
        if re.search(r'\[64\] WR DONE failures=\d+', log) or vm.proc.poll() is not None: break
        time.sleep(0.3)
    log = vm.text()
    check('guest script finished', re.search(r'\[64\] WR DONE failures=(\d+)', log), log[-400:])
    for run in chosen:
        tag = tag_of(*run); lines = re.findall(r'\[64\] WR %s\| ([^\r\n]*)' % re.escape(tag), log)
        end = re.search(r'\[64\] WR END tag=%s status=(\S+)' % re.escape(tag), log)
        summary = next((l for l in lines if ' SUMMARY ' in l), '')
        check('%s: ended without a failed check (%s)' % (tag, summary[-40:]), end and end.group(1) == '0' and ' fail=0 ' in summary, lines[-6:])
    for r in rows:
        if r['scene'] == 'flat' and r['size'] == '%dx%d' % SCREEN and 'presented_fps' in r:
            check('the flat scene at %s (vsync %d) is presented at %.1f frames a second (wanted: %.0f or more)' % (r['size'], r['vsync'], r['presented_fps'], args.min_flat),
                  r['presented_fps'] >= args.min_flat, r)
    kernel = [line for line in log.splitlines() if 'KERNEL_FAULT' in line or '!KR:' in line]
    check('no kernel fault', not kernel, kernel[:5])
    result['passed'] = all(item['ok'] for item in checks)
finally:
    if vm: vm.close()
    if servers: servers.close()
    result['wall_seconds'] = round(time.time() - started, 1); result['failed'] = [item for item in checks if not item['ok']]
    (WORK / 'result.json').write_text(json.dumps(result, indent=1) + '\n'); (WORK / 'table.txt').write_text(table())
print(table())
print('PASS Windows graphics frame rates (%s, %d runs, %d checks)' % (args.mode, len(rows), len(checks)) if result['passed']
      else 'FAIL Windows graphics frame rates (%s): %d of %d checks failed' % (args.mode, len(result['failed']), len(checks)))
sys.exit(0 if result['passed'] else 1)
