"""Real Windows games under Wine on NexusOS: install, start, play with keyboard and mouse, sound, frame rate, exit.

    python -I tests/test_wine_games.py WORK --disk PREPARED.img --games-disk GAMES.img [--only NAME,...] [--list]
           [--accel auto|whpx|tcg] [--smp 4] [--memory 3072] [--qmp-port 4970] [--http-port 9370] [--keep] [--fresh]

PREPARED.img  a desktop disk with Wine and everything of the games round installed (gpu_userland.py, gamegfx_install.py,
              gameio_install.py, gameplay_install.py, the rebuilt winewayland.so). Only read: booted through an overlay
              that gets the worktree's Aurora, the runner and nexus-game-tool.
GAMES.img     the games disk (arch/x86_64/games_disk.py). Created when it does not exist; it is written (the Wine prefix
              /games/wine and the installed games stay on it, as on the user's PC), so give it a file of the test.
The games are not in the tree: tests/wine/games-lock.json pins each download (URL, size, SHA-256, licence); the files
are read from the folder NEXUS_GAMES_CACHE and checked against the lock.

Per game, one boot: the files go from the host to /games/incoming with the user's tool (`games add`), an installer is
run, the game is started with Wine, the host waits for its window, plays (keys and mouse through QMP while
`nexus-game-tool fps` counts the frames the compositor got from the game), takes screendumps, the sound card's output
is captured to a wav file, the game is ended and no Wine process may be left.
Results: WORK/result.json, WORK/<game>/*.png (look at them: "gameplay reached" is judged from the pictures),
WORK/<game>/serial.log, WORK/<game>/audio.wav while --keep.
"""
from pathlib import Path
import argparse
import hashlib
import json
import os
import re
import shutil
import sys
import time
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import aurora_vm  # noqa: E402
import wine_host  # noqa: E402
import wine_io_vm as io  # noqa: E402

ap = argparse.ArgumentParser()
ap.add_argument('work', type=Path)
ap.add_argument('--disk', type=Path)
ap.add_argument('--games-disk', type=Path)
ap.add_argument('--only', default='')
ap.add_argument('--list', action='store_true')
ap.add_argument('--accel', default='auto')
ap.add_argument('--smp', type=int, default=4)
ap.add_argument('--memory', type=int, default=3072)
ap.add_argument('--qmp-port', type=int, default=4970)
ap.add_argument('--http-port', type=int, default=9370)
ap.add_argument('--tcp-port', type=int, default=9371)
ap.add_argument('--keep', action='store_true', help='keep overlays and audio captures')
ap.add_argument('--fresh', action='store_true', help='install again even when the game is on the games disk')
ap.add_argument('--winedebug', default='-all')
ap.add_argument('--env', action='append', default=[])
ap.add_argument('--trace', default='', help='WINEDEBUG channels for the game only (e.g. +d3d): written to /games/trace.log and summarized')
ap.add_argument('--first-seconds', type=int, default=0, help='how long to wait for the first frames (default: the game\'s entry)')
ap.add_argument('--pcsample', default='', help='DELAY,SECONDS: sample the game\'s threads (where their time goes, by library) that long after its start')
ap.add_argument('--install-debug', action='store_true', help='run the installer with WAYLAND_DEBUG=1 into /games/install-debug.log and print its end')
ap.add_argument('--steam-seconds', type=int, default=1500, help='steam: how long to wait for the sign-in window (the first start downloads the client)')
ap.add_argument('--mode', default='default', choices=('default', 'gpu', 'venus'), help='the launcher\'s display: default = everything on the CPU; gpu = build.py --gpu (virgl: OpenGL on the host GPU)')
ap.add_argument('--profile', action='store_true', help='CPU time per thread and Aurora statistics while the game plays')
ap.add_argument('--from-desktop', default='', help='NAME: start the game through the desktop - Spotlight, this name, Enter - instead of the runner (the entry of the installed program must exist)')
ap.add_argument('--steam-watch', type=int, default=0, help='steam: SECONDS to keep watching after the sign-in window came (a shot every 30 s)')
ap.add_argument('--devtools', action='store_true', help='steam: start the client with -cef-enable-debugging and ask its pages what they are doing (DevTools through a forwarded port)')
ap.add_argument('--devtools-port', type=int, default=0, help='host port the guest connects to for --devtools (default: --http-port + 2)')
ap.add_argument('--winedbg-bt', type=int, default=0, help='SECONDS after the start: `winedbg --command "bt all"` (every thread of every Windows process) into /games/winedbg-bt.txt')
ap.add_argument('--stackscan', type=int, default=0, help='SECONDS after the start: nexus-stackscan of the processes named by --stackscan-names into /games/stackscan.txt')
ap.add_argument('--stackscan-names', default='CrBrowserMain CrRendererMain CrGpuMain steam.exe', help='main thread names (/proc/PID/comm) of the processes to scan, blank separated')
ap.add_argument('--stage', action='append', default=[], help='HOSTFILE:GUESTPATH - one more file in the system disk overlay (repeatable); the last colon separates')
ap.add_argument('--before', type=Path, help='a host file of shell commands (one a line) run in the guest before the game starts')
ap.add_argument('--later', type=int, default=0, help='SECONDS after the start of the game: run the commands of --later-file in the guest (output: /games/later.txt)')
ap.add_argument('--later-file', type=Path, help='a host file of shell commands, one a line')
ap.add_argument('--cmdline', default='', help='kernel command line options for the VM; "::" stands for "=" (cmd.exe splits arguments there): yama.ptrace_scope::0 for --stackscan-ptrace')
ap.add_argument('--stackscan-ptrace', action='store_true', help='--stackscan also runs nexus-stackscan in its ptrace mode (every unix thread with its registers; needs --cmdline yama.ptrace_scope=0)')
ap.add_argument('--rip-sample', type=int, default=0, help='steam: SECONDS of instruction-pointer samples of every CPU (QEMU monitor) at the start of the client: kernel functions by name, user mode, halted')
ap.add_argument('--profile-start', default='', help='SECONDSxCOUNT: CPU time per thread and memory from the moment the game starts, COUNT windows of SECONDS each')
ap.add_argument('--game-arg', action='append', default=[], help='one more argument for the game (repeatable)')
args = ap.parse_args()
DEVTOOLS = None
if args.devtools:
    args.game_arg = [*args.game_arg, '-cef-enable-debugging', '-devtools-port', '9333']
    args.devtools_port = args.devtools_port or args.http_port + 2

WORK = args.work.resolve()
LOCK = {e['name']: e for e in json.loads((ROOT / 'tests/wine/games-lock.json').read_text())}
CACHE = Path(os.environ.get('NEXUS_GAMES_CACHE', ROOT / 'arch/x86_64/out/games-cache'))
WINE = '/usr/bin/wine'
TOOL = '/usr/bin/nexus-game-tool'
G = '/games/incoming'                       # where `games add` puts things
GAME_LOG = '/games/game-output.log'         # the game's stdout + stderr of the last run
GPU = args.mode in ('gpu', 'venus')
GFX_TOOL = '/usr/bin/nexus-gfx-tool'        # gpu mode: QMP screendump has no picture, the guest takes it (gamegfx_user.c)
SHOTS = '/games/test-shot-%s-%s.nxframe'
C = '/games/wine/drive_c'                   # the session's Wine prefix on the games disk (aurora_games.c)
games_disk = aurora_vm.module('nexus_games_disk_test', ROOT / 'arch/x86_64/games_disk.py')
checks = []
result = {'games': {}, 'checks': checks}


def check(game, name, ok, detail=''):
    checks.append({'game': game, 'check': name, 'ok': bool(ok), 'detail': str(detail)[:1500]})
    print('%s %-14s %s%s' % ('PASS' if ok else 'FAIL', game, name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)
    return bool(ok)


def cached(name):
    entry = LOCK[name]; path = CACHE / entry['file']
    if not path.is_file(): raise SystemExit('missing in the cache: %s (%s)' % (path, entry['url']))
    h = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''): h.update(block)
    if path.stat().st_size != entry['bytes'] or h.hexdigest() != entry['sha256']: raise SystemExit('not the pinned file: %s' % path)
    return path


def extracted(name):
    """The pinned zip unpacked on the host (what a user does before copying a game folder over) -> folder."""
    target = WORK / 'stage' / name
    if not target.is_dir():
        scratch = WORK / 'stage' / (name + '.part'); shutil.rmtree(scratch, ignore_errors=True)
        with zipfile.ZipFile(cached(name)) as z: z.extractall(scratch)
        scratch.rename(target)
    return target


# ---------------------------------------------------------------- how each game is played
class Play:
    """One game's session: the VM, the log conductor, shots and input helpers for the play functions."""
    def __init__(self, name, vm, c, folder):
        self.name, self.vm, self.c, self.folder = name, vm, c, folder; self.shots = {}

    def shot(self, label):
        picture = self.c.shot(label)
        if picture is not None: self.shots[label] = picture
        return picture

    def changed(self, a, b, box=None):
        """Share of the sample points (a grid) that differ between two shots, inside box (x, y, w, h) or everywhere."""
        pa, pb = self.shots.get(a), self.shots.get(b)
        if pa is None or pb is None or pa.size != pb.size: return 0.0
        x0, y0, w, h = box or (0, 0, pa.width, pa.height); total = differ = 0
        for y in range(y0 + 4, y0 + h - 4, max(4, h // 90)):
            for x in range(x0 + 4, x0 + w - 4, max(4, w // 160)):
                p, q = pa.getpixel((x, y)), pb.getpixel((x, y)); total += 1
                if abs(p[0] - q[0]) + abs(p[1] - q[1]) + abs(p[2] - q[2]) > 36: differ += 1
        return differ / total if total else 0.0

    def hold(self, keys, seconds):
        for k in keys: self.vm.key(k, True)
        time.sleep(seconds)
        for k in reversed(keys): self.vm.key(k, False)

    def taps(self, key, count=1, gap=0.6):
        for _ in range(count): self.vm.tap(key); time.sleep(gap)

    def look(self, dx, dy=0): self.vm.move(dx, dy, step=30, delay=0.02)


def play_cavestory(p, phase):
    if phase == 'start':                      # title -> "New" -> the intro text -> the first cave
        time.sleep(6); p.shot('title'); p.taps('z', 1, 4); p.shot('intro')
        p.taps('z', 40, 1.0); time.sleep(5); p.shot('cave')
    elif phase == 'input': p.hold(['right'], 2.0); p.taps('z', 3, 0.5); p.hold(['left'], 2.0); p.taps('z', 2, 0.5)
    elif phase == 'quit': p.vm.tap('esc'); time.sleep(1.5); p.vm.tap('esc'); time.sleep(1.0)


def play_doom(p, phase):                       # -warp puts the player into the first level
    if phase == 'start': time.sleep(8); p.shot('level')
    elif phase == 'input':
        p.hold(['up'], 2.0); p.hold(['right'], 1.0); p.taps('ctrl', 4, 0.4); p.hold(['up'], 1.5); p.hold(['left'], 1.0); p.taps('ctrl', 3, 0.4)
    elif phase == 'quit': pass


def play_gzdoom(p, phase):
    if phase == 'start': time.sleep(12); p.shot('level')
    elif phase == 'input':
        p.hold(['w'], 1.5); p.look(600); p.vm.click(); time.sleep(0.4); p.vm.click(); p.look(-1200); p.hold(['w'], 1.5); p.vm.click(); p.look(600, 0)
    elif phase == 'quit': pass


def play_supertux(p, phase):
    if phase == 'start': time.sleep(14); p.shot('level')
    elif phase == 'input': p.hold(['right'], 2.5); p.taps('spc', 3, 0.5); p.hold(['right', 'spc'], 1.5); p.hold(['left'], 1.0)
    elif phase == 'quit': pass


def play_openttd(p, phase):
    if phase == 'start': time.sleep(14); p.shot('map')
    elif phase == 'input': p.hold(['right'], 2.0); p.hold(['down'], 2.0); p.hold(['left'], 1.5); p.hold(['up'], 1.5)
    elif phase == 'quit': pass


def play_assaultcube(p, phase):
    if phase == 'start':                       # the first start shows a welcome menu over the map: its OK button
        time.sleep(18); p.shot('loaded')
        p.vm.move_to(652, 607); time.sleep(0.5); p.vm.click(); time.sleep(2.0); p.vm.click(); time.sleep(1.5); p.shot('ingame')
    elif phase == 'input':
        p.hold(['w'], 1.5); p.look(800); p.vm.click(); time.sleep(0.3); p.vm.click(); p.look(-1600); p.hold(['w'], 1.5); p.taps('spc', 2, 0.4); p.look(800, 0)
    elif phase == 'quit': pass


class DevtoolsPool:
    """Connections the guest's nexus-tcprelay --out opened to this port; each one is joined to the program's DevTools
    port in the guest as soon as this side writes to it."""
    def __init__(self, port):
        import socket, threading
        self.port = port; self.ready = []; self.lock = threading.Lock()
        self.server = socket.socket(); self.server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.server.bind(('127.0.0.1', port)); self.server.listen(16)
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try: connection, _ = self.server.accept()
            except OSError: return
            with self.lock: self.ready.append(connection)

    def take(self, seconds=20):
        end = time.time() + seconds
        while time.time() < end:
            with self.lock:
                if self.ready: return self.ready.pop(0)
            time.sleep(0.2)
        raise OSError('the guest opened no relay connection in %d s' % seconds)


# The page's own web font: fetched again and loaded as a FontFace from the bytes (does it decode?).
FONT_PROBE = '''(async()=>{var u=(performance.getEntriesByType("resource").filter(e=>e.name.includes("uifont")||e.name.includes(".woff")||e.name.includes(".ttf")).map(e=>e.name)[0])||"https://steamloopback.host/custom_fonts/clientui.uifont?MotivaSans-Regular";
try{var r=await fetch(u);var b=new Uint8Array(await r.arrayBuffer());var head=Array.from(b.slice(0,12)).map(x=>x.toString(16)).join(" ");var msg="";
try{var f=new FontFace("ProbeFont",b.buffer);await f.load();document.fonts.add(f);msg="FontFace ok "+f.status}catch(e){msg="FontFace FAILS: "+e}
return u.slice(-60)+" -> "+r.status+" type="+r.headers.get("content-type")+" bytes="+b.length+" head="+head+" | "+msg}catch(e){return "fetch FAILS: "+e+" "+u}})()'''
# Which installed fonts the usual names give (the width of a test string differs per font; "none" = the last resort).
LOCAL_FONTS = '''(async()=>{var out=[],host=document.body||document.documentElement;
for(var n of ["Motiva Sans","ProbeFont","Arial","Helvetica","Tahoma","Liberation Sans","DejaVu Sans","Noto Sans","Segoe UI","Times New Roman","sans-serif","serif","monospace"]){
var e=document.createElement("span");e.style.cssText=`position:absolute;left:-9999px;top:0;font-size:20px;line-height:normal;white-space:nowrap;font-family:${n.includes("-")&&!n.includes(" ")?n:`'${n}'`}, 'NoSuchFontAnywhere'`;
if(n=="sans-serif"||n=="serif"||n=="monospace")e.style.fontFamily=n;e.textContent="Sign in with account name";host.appendChild(e);var r=e.getBoundingClientRect();out.push(n+"="+Math.round(r.width)+"x"+Math.round(r.height));e.remove()}
return out.join(" ")})()'''


def devtools_report(pool, seconds=8):
    """The pages of a Chromium-based program in the guest (DevTools protocol through the relay connections): what
    each one is, and what it says for `seconds`."""
    import base64, json as js, os as _os, socket, struct

    def http(path):
        connection = pool.take(); connection.settimeout(40)
        connection.sendall(('GET %s HTTP/1.1\r\nHost: 127.0.0.1:9333\r\nConnection: close\r\n\r\n' % path).encode()); data = b''
        while True:
            head, _, body = data.partition(b'\r\n\r\n'); length = re.search(rb'content-length: *(\d+)', head, re.I)
            if _ and length and len(body) >= int(length.group(1)): break
            part = connection.recv(65536)
            if not part: break
            data += part
        connection.close(); head, _, body = data.partition(b'\r\n\r\n')
        if b' 200 ' not in head.split(b'\r\n')[0]: raise OSError('answer: %r' % head[:100])
        return js.loads(body.decode('utf-8', 'replace'))

    class Socket:
        def __init__(self, path):
            self.s = pool.take(); self.s.settimeout(15); self.n = 0; self.events = []
            key = base64.b64encode(_os.urandom(16)).decode()
            self.s.sendall(('GET %s HTTP/1.1\r\nHost: 127.0.0.1:9333\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n' % (path, key)).encode())
            head = b''
            while b'\r\n\r\n' not in head:
                part = self.s.recv(4096)
                if not part: raise OSError('closed during the handshake')
                head += part
            if b' 101 ' not in head.split(b'\r\n')[0]: raise OSError('no upgrade: %r' % head[:80])
            self.buffer = head.split(b'\r\n\r\n', 1)[1]

        def send(self, method, params=None):
            self.n += 1; data = js.dumps({'id': self.n, 'method': method, 'params': params or {}}).encode(); mask = _os.urandom(4)
            head = bytes([0x81]) + (bytes([0x80 | len(data)]) if len(data) < 126 else bytes([0x80 | 126]) + struct.pack('>H', len(data)) if len(data) < 65536 else bytes([0x80 | 127]) + struct.pack('>Q', len(data)))
            self.s.sendall(head + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data))); return self.n

        def need(self, count):
            while len(self.buffer) < count:
                part = self.s.recv(65536)
                if not part: raise OSError('closed')
                self.buffer += part
            data, self.buffer = self.buffer[:count], self.buffer[count:]; return data

        def receive(self, timeout):
            self.s.settimeout(timeout); text = b''
            while True:
                first, second = self.need(2); length = second & 0x7F
                if length == 126: length = struct.unpack('>H', self.need(2))[0]
                elif length == 127: length = struct.unpack('>Q', self.need(8))[0]
                data = self.need(length)
                if first & 0x0F in (0, 1): text += data
                if first & 0x0F == 8: raise OSError('closed by the page')
                if first & 0x80 and first & 0x0F in (0, 1): return js.loads(text.decode('utf-8', 'replace'))

        def ask(self, expression, timeout=10, wait=False):
            wanted = self.send('Runtime.evaluate', {'expression': expression, 'returnByValue': True, 'awaitPromise': wait}); end = time.time() + timeout
            while time.time() < end:
                try: message = self.receive(max(0.2, end - time.time()))
                except (socket.timeout, TimeoutError): break
                if message.get('id') == wanted:
                    result = message.get('result', {}); value = result.get('result', {})
                    return ('EXCEPTION ' + str(result['exceptionDetails'].get('text')) + ' ' + str(result['exceptionDetails'].get('exception', {}).get('description'))[:200]) if 'exceptionDetails' in result else value.get('value', value.get('description'))
                self.events.append(message)
            return 'NO ANSWER in %d s (the page does not run JavaScript now)' % timeout

    try: version = http('/json/version'); pages = http('/json/list')
    except Exception as error: print('   devtools: not reachable: %r' % (error,), flush=True); return
    print('   devtools: %s; %d pages' % (version.get('Browser'), len(pages)), flush=True)
    for page in pages[:8]:
        print('   devtools page [%s] title=%r url=%s' % (page.get('type'), page.get('title'), str(page.get('url'))[:110]), flush=True)
        if not page.get('webSocketDebuggerUrl'): continue
        path = '/' + str(page.get('webSocketDebuggerUrl', '')).split('/', 3)[-1]
        try:
            ws = Socket(path)
            for label, expression in (('readyState', 'document.readyState'), ('href', 'location.href.slice(0,120)'), ('SteamClient', 'typeof SteamClient + " " + Object.keys(window.SteamClient||{}).length'),
                                      ('body', '(document.body ? document.body.innerText : "(no body)").slice(0,200)'), ('scripts', 'document.scripts.length'),
                                      ('uptime_s', 'Math.round(performance.now()/1000)'),
                                      ('fonts', 'document.fonts.status+" "+JSON.stringify(Array.from(document.fonts).slice(0,14).map(f=>f.family+"/"+f.weight+":"+f.status))'),
                                      ('text nodes', '(function(){var w=document.createTreeWalker(document.body,NodeFilter.SHOW_TEXT),n,out=[];while((n=w.nextNode())&&out.length<5){var t=n.textContent.trim();if(!t)continue;var e=n.parentElement,s=getComputedStyle(e),r=e.getBoundingClientRect();out.push([t.slice(0,22),s.fontFamily.slice(0,44),s.fontSize,s.color,s.visibility,s.opacity,Math.round(r.width)+"x"+Math.round(r.height)])}return JSON.stringify(out)})()'),
                                      ('last resources', 'JSON.stringify(performance.getEntriesByType("resource").slice(-8).map(e=>[e.name.slice(-48),Math.round(e.startTime),Math.round(e.duration),e.transferSize]))'),
                                      ('pending', 'JSON.stringify(performance.getEntriesByType("resource").filter(e=>!e.responseEnd).map(e=>e.name.slice(-60)).slice(0,8))'),
                                      ('windows', 'JSON.stringify((window.g_PopupManager&&g_PopupManager.GetPopups?g_PopupManager.GetPopups():[]).map(p=>p.m_strName||p.title).slice(0,10))'),
                                      ('login', 'JSON.stringify(window.App ? {state: App.m_eLoginState, user: !!App.m_CurrentUser, cm: App.m_cm ? App.m_cm.m_bConnected : null} : "no App")')):
                print('      %-15s %s' % (label, str(ws.ask(expression))[:330]), flush=True)
            print('      %-15s %s' % ('font file', str(ws.ask(FONT_PROBE, 30, True))[:700]), flush=True)
            print('      %-15s %s' % ('local fonts', str(ws.ask(LOCAL_FONTS, 30, True))[:700]), flush=True)
            ws.send('Runtime.enable'); ws.send('Log.enable'); end = time.time() + seconds
            while time.time() < end and len(ws.events) < 200:
                try: message = ws.receive(max(0.2, end - time.time()))
                except (socket.timeout, TimeoutError): break
                ws.events.append(message)
            lines = 0
            for message in ws.events:
                method = message.get('method', ''); params = message.get('params', {})
                if method == 'Runtime.consoleAPICalled': text = '%s: %s' % (params.get('type'), ' '.join(str(a.get('value', a.get('description', '')))[:160] for a in params.get('args', [])))
                elif method == 'Runtime.exceptionThrown': detail = params.get('exceptionDetails', {}); text = 'EXCEPTION %s %s' % (detail.get('text'), str(detail.get('exception', {}).get('description'))[:300])
                elif method == 'Log.entryAdded': entry = params.get('entry', {}); text = 'log %s: %s %s' % (entry.get('level'), str(entry.get('text'))[:200], str(entry.get('url', ''))[-60:])
                else: continue
                lines += 1
                if lines <= 40: print('      console         %s' % text[:400], flush=True)
            ws.s.close()
        except Exception as error: print('      devtools page failed: %r' % (error,), flush=True)


def rip_sample(p, seconds):
    import bisect, collections, struct
    elf = (ROOT / 'arch/x86_64/out/kernel.elf').read_bytes()
    h = struct.unpack_from('<16sHHIQQQIHHHHHH', elf); shoff, shent, shnum = h[6], h[11], h[12]
    secs = [struct.unpack_from('<IIQQQQIIQQ', elf, shoff + i * shent) for i in range(shnum)]
    funcs = []
    for sec in secs:
        if sec[1] != 2: continue
        off, size, link, ent = sec[4], sec[5], sec[6], sec[9]; stroff = secs[link][4]
        for j in range(size // ent):
            name, info, other, shndx, value, sz = struct.unpack_from('<IBBHQQ', elf, off + j * ent)
            if (info & 0xF) == 2 and value: funcs.append((value, sz, elf[stroff + name:elf.index(b'\0', stroff + name)].decode()))
    funcs.sort(); addrs = [f[0] for f in funcs]; top = funcs[-1][0] + max(funcs[-1][1], 0x1000) if funcs else 0
    counts = collections.Counter(); total = 0; end = time.time() + seconds
    while time.time() < end and p.vm.proc.poll() is None:
        try: text = p.vm.hmp('info registers -a')
        except Exception as error: print('rip sample failed', repr(error)[:200], flush=True); break
        if not isinstance(text, str): text = str(text)
        for block in re.split(r'(?=CPU#\d+)', text):
            m = re.search(r'RIP=([0-9a-fA-F]+)', block)
            if not m: continue
            rip = int(m.group(1), 16); cpl = re.search(r'CPL=(\d)', block); hlt = re.search(r'HLT=(\d)', block); total += 1
            if hlt and hlt.group(1) == '1': counts['(halted)'] += 1
            elif cpl and cpl.group(1) == '3': counts['(user mode)'] += 1
            elif addrs and addrs[0] <= rip < top:
                i = bisect.bisect_right(addrs, rip) - 1; counts[funcs[i][2]] += 1
            else: counts['(kernel, other %x)' % (rip >> 20)] += 1
        time.sleep(0.03)
    print('   rip samples: %d over %d s' % (total, seconds), flush=True)
    for name, n in counts.most_common(28): print('      rip %5.1f %%  %s' % (n * 100.0 / max(total, 1), name), flush=True)


def play_steam(p, phase):
    """The Steam client: the bootstrapper downloads the client (hundreds of MB), then the sign-in window must come.
    Nothing is typed: no account. Shots every 30 s show how far it gets."""
    if phase == 'start':
        if args.rip_sample: rip_sample(p, args.rip_sample)
        if args.devtools:
            for wait in (60, 60, 90):
                time.sleep(wait); print('   devtools after %d more seconds (relay connections waiting: %d):' % (wait, len(DEVTOOLS.ready)), flush=True); devtools_report(DEVTOOLS)
        end = time.time() + args.steam_seconds; n = 0; seen = set()
        while time.time() < end and p.vm.proc.poll() is None:
            time.sleep(30); n += 1; p.shot('steam%02d' % n)
            titles = set(w[1] for w in p.c.all(r'AURORA (?:WINDOW|TITLE) app=(\S*) title=([^\r\n]*?) x=(-?\d+) y=(-?\d+)', after=0))
            for t in sorted(titles - seen): print('steam window:', t, flush=True)
            seen |= titles
            if any(re.search(r'Sign in', t) for t in titles):
                time.sleep(20); p.shot('steam-signin')
                for k in range(args.steam_watch // 30): time.sleep(30); p.shot('steam-signin-%02d' % (k + 1))   # does the page inside the window get painted?
                break
            if any('Fatal Error' in t for t in titles): time.sleep(5); p.shot('steam-fatal'); break
    elif phase == 'input': time.sleep(6)


def play_idle(p, phase):
    if phase == 'start': time.sleep(12); p.shot('started')
    elif phase == 'input': time.sleep(5)


CPU_SAMPLE = '''# CPU time per thread over $1 seconds: "CPU <ticks> <user> <kernel> <name> <pid/task>" (100 ticks = one CPU for a second)
snap() {
  for t in /proc/[0-9]*/task/[0-9]*; do
    if read a b c d e f g h i j k l m u s rest < "$t/stat"; then echo "$t $b $u $s"; fi
  done 2>/dev/null | sort
}
snap > /tmp/cpu.a; sleep "$1"; snap > /tmp/cpu.b
join /tmp/cpu.a /tmp/cpu.b | while read t b1 u1 s1 b2 u2 s2; do du=$((u2-u1)); ds=$((s2-s1)); if [ "$((du+ds))" -gt 3 ]; then echo "CPU $((du+ds)) $du $ds $b1 $t"; fi; done
for p in /proc/[0-9]*; do echo "CMD ${p#/proc/} $(tr '\\0' ' ' < $p/cmdline 2>/dev/null | cut -c1-110)"; done
echo CPU-DONE
'''


def cave_config(display_mode):
    """Cave Story's Config.dat (what DoConfig.exe writes): 0 fullscreen 16-bit (also without the file), 1 window 320x240,
    2 window 640x480, 3 fullscreen 24-bit, 4 fullscreen 32-bit."""
    import struct
    return b'DOUKUTSU20041206'.ljust(0x20, b'\0') + b'Courier New'.ljust(0x40, b'\0') + struct.pack('<5i8i', 0, 0, 0, display_mode, 0, 1, 2, 3, 4, 5, 6, 7, 8)


GAMES = {
    'cavestory': dict(
        title='Cave Story 1.0.0.6 (Studio Pixel)', api='DirectDraw 7, DirectSound', bits=32, kind='zip',
        add=[('cavestory', 'extract', 'cavestory')],
        cwd=G + '/cavestory/doukutsu', argv=[G + '/cavestory/doukutsu/Doukutsu.exe'],
        window=r'[^\r\n]*', play=play_cavestory, target=50, min_changed=0.002),   # a small sprite in a dark cave
    'cavestory-window': dict(
        title='Cave Story 1.0.0.6, 640x480 window', api='DirectDraw 7 (windowed), DirectSound', bits=32, kind='zip',
        add=[('cavestory', 'extract', 'cavestory-w')], stage_files={'doukutsu/Config.dat': cave_config(2)},
        cwd=G + '/cavestory-w/doukutsu', argv=[G + '/cavestory-w/doukutsu/Doukutsu.exe'],
        window=r'[^\r\n]*', play=play_cavestory, target=50, min_changed=0.001),
    'cavestory-fs32': dict(
        title='Cave Story 1.0.0.6, fullscreen 32-bit', api='DirectDraw 7 (640x480x32 exclusive), DirectSound', bits=32, kind='zip',
        add=[('cavestory', 'extract', 'cavestory-32')], stage_files={'doukutsu/Config.dat': cave_config(4)},
        cwd=G + '/cavestory-32/doukutsu', argv=[G + '/cavestory-32/doukutsu/Doukutsu.exe'],
        window=r'[^\r\n]*', play=play_cavestory, target=50),
    'chocolate-doom': dict(
        title='Chocolate Doom 3.1.0 + Freedoom 0.13 (Phase 1)', api='SDL2 (Direct3D 9 renderer), SDL_mixer', bits=32, kind='zip',
        add=[('chocolate-doom', 'extract', 'chocolate-doom'), ('freedoom', 'extract', 'freedoom')],
        cwd=G + '/chocolate-doom', argv=[G + '/chocolate-doom/chocolate-doom.exe', '-iwad', 'Z:' + (G + '/freedoom/freedoom-0.13.0/freedoom1.wad').replace('/', '\\'),
                                         '-warp', '1', '1', '-window', '-geometry', '1280x800'],
        window=r'[^\r\n]*', play=play_doom, target=35),
    'gzdoom': dict(
        title='GZDoom 4.14.2 + Freedoom 0.13 (Phase 2), OpenGL ES backend', api='OpenGL (GZDoom\'s GLES renderer), OpenAL Soft', bits=64, kind='zip',
        add=[('gzdoom', 'extract', 'gzdoom'), ('freedoom', 'extract', 'freedoom')],
        cwd=G + '/gzdoom', argv=[G + '/gzdoom/gzdoom.exe', '-iwad', 'Z:' + (G + '/freedoom/freedoom-0.13.0/freedoom2.wad').replace('/', '\\'),
                                 '+map', 'map01', '+vid_preferbackend', '2', '+vid_fullscreen', '0', '-width', '1280', '-height', '720'],
        window=r'[^\r\n]*', play=play_gzdoom, target=60, first_seconds=240),
    'gzdoom-gl45': dict(
        title='GZDoom 4.14.2 + Freedoom 0.13 (Phase 2), default OpenGL 4.5 backend', api='OpenGL 4.5 core, OpenAL Soft', bits=64, kind='zip',
        add=[('gzdoom', 'extract', 'gzdoom'), ('freedoom', 'extract', 'freedoom')],
        cwd=G + '/gzdoom', argv=[G + '/gzdoom/gzdoom.exe', '-iwad', 'Z:' + (G + '/freedoom/freedoom-0.13.0/freedoom2.wad').replace('/', '\\'),
                                 '+map', 'map01', '+vid_preferbackend', '0', '+vid_fullscreen', '0', '-width', '1280', '-height', '720'],
        window=r'[^\r\n]*', play=play_gzdoom, target=60, first_seconds=240),
    'gzdoom-vulkan': dict(
        title='GZDoom 4.14.2 + Freedoom 0.13 (Phase 2), Vulkan', api='Vulkan (lavapipe), OpenAL', bits=64, kind='zip',
        add=[('gzdoom', 'extract', 'gzdoom'), ('freedoom', 'extract', 'freedoom')],
        cwd=G + '/gzdoom', argv=[G + '/gzdoom/gzdoom.exe', '-iwad', 'Z:' + (G + '/freedoom/freedoom-0.13.0/freedoom2.wad').replace('/', '\\'),
                                 '+map', 'map01', '+vid_preferbackend', '1', '+vid_fullscreen', '0', '-width', '1280', '-height', '720'],
        window=r'[^\r\n]*', play=play_gzdoom, target=60),
    'supertux': dict(
        title='SuperTux 0.6.3', api='SDL2, OpenGL, OpenAL', bits=64, kind='MSI',
        add=[('supertux', 'file', None)],
        install=[[WINE, 'msiexec', '/i', 'Z:' + (G + '/SuperTux-v0.6.3-win64.msi').replace('/', '\\'), '/qn']],
        installed=C + '/Program Files/SuperTux/bin/supertux2.exe',
        cwd=C + '/Program Files/SuperTux/bin',
        argv=[C + '/Program Files/SuperTux/bin/supertux2.exe', '--window', '--geometry', '1280x720',
              r'C:\Program Files\SuperTux\data\levels\world1\welcome_antarctica.stl'],
        window=r'[^\r\n]*', play=play_supertux, target=60),
    'openttd': dict(
        title='OpenTTD 14.1 + OpenGFX 7.1', api='Win32 GDI / OpenGL video driver', bits=64, kind='zip',
        add=[('openttd', 'extract', 'openttd'), ('opengfx', 'extract', 'openttd-baseset')],
        prepare=[['/bin/sh', '-c', 'mkdir -p "$1/baseset" && cp -n "$2"/*.tar "$1/baseset/"', 'sh', G + '/openttd/openttd-14.1-windows-win64', G + '/openttd-baseset']],
        cwd=G + '/openttd/openttd-14.1-windows-win64', argv=[G + '/openttd/openttd-14.1-windows-win64/openttd.exe', '-g', '-r', '1280x720', '-x'],
        window=r'[^\r\n]*', play=play_openttd, target=30),
    'assaultcube': dict(
        title='AssaultCube 1.3.0.2', api='SDL2, OpenGL (legacy), OpenAL; mouselook', bits=32, kind='NSIS',
        add=[('assaultcube', 'file', None)],
        install=[[WINE, 'Z:' + (G + '/AssaultCube_v1.3.0.2_LockdownEdition.exe').replace('/', '\\'), '/S']],
        installed=C + '/Program Files (x86)/AssaultCube 1.3.0.2/bin_win32/ac_client.exe',
        cwd=C + '/Program Files (x86)/AssaultCube 1.3.0.2',
        argv=[C + '/Program Files (x86)/AssaultCube 1.3.0.2/bin_win32/ac_client.exe', '--home=C:\\users\\nexus\\Documents\\AssaultCube', '--init', '-t0', '-w1280', '-h720',
              '--loadmap=ac_desert'],
        window=r'[^\r\n]*', play=play_assaultcube, target=60),
    'love': dict(
        title='LOVE 11.5 (no-game screen)', api='SDL2, OpenGL 2.1+', bits=64, kind='zip',
        add=[('love', 'extract', 'love')],
        cwd=G + '/love/love-11.5-win64', argv=[G + '/love/love-11.5-win64/love.exe'],
        window=r'[^\r\n]*', play=play_idle, target=60),
    'godot': dict(
        title='Godot 4.3 project manager (Vulkan)', api='Vulkan (lavapipe)', bits=64, kind='zip',
        add=[('godot', 'extract', 'godot')],
        cwd=G + '/godot', argv=[G + '/godot/Godot_v4.3-stable_win64.exe', '--project-manager', '--windowed', '--resolution', '1280x720'],
        window=r'[^\r\n]*', play=play_idle, target=60),
    'godot-gl': dict(
        title='Godot 4.3 project manager (OpenGL 3 compatibility renderer)', api='OpenGL 3.3', bits=64, kind='zip',
        add=[('godot', 'extract', 'godot')],
        cwd=G + '/godot', argv=[G + '/godot/Godot_v4.3-stable_win64.exe', '--project-manager', '--rendering-driver', 'opengl3', '--windowed', '--resolution', '1280x720'],
        window=r'[^\r\n]*', play=play_idle, target=60),
    'heaven-gl': dict(
        title='Unigine Heaven 4.0 benchmark, OpenGL', api='OpenGL 4.0 (Unigine), OpenAL', bits=32, kind='Inno Setup',
        add=[('unigine-heaven', 'file', None)],
        install=[[WINE, 'Z:' + (G + '/Unigine_Heaven-4.0.exe').replace('/', '\\'), '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-']],
        installed=C + '/Program Files (x86)/Unigine/Heaven Benchmark 4.0/bin/Heaven.exe',
        cwd=C + '/Program Files (x86)/Unigine/Heaven Benchmark 4.0/bin',
        argv=[C + '/Program Files (x86)/Unigine/Heaven Benchmark 4.0/bin/Heaven.exe', '-project_name', 'Heaven', '-data_path', '../', '-engine_config', '../data/heaven_4.0.cfg',
              '-system_script', 'heaven/unigine.cpp', '-sound_app', 'openal', '-video_app', 'opengl', '-video_multisample', '0', '-video_fullscreen', '0',
              '-video_mode', '-1', '-video_width', '1280', '-video_height', '720', '-extern_define', 'RELEASE,LANGUAGE_EN,QUALITY_LOW,TESSELLATION_DISABLED'],
        window=r'[^\r\n]*', play=play_idle, target=60, first_seconds=600),
    'heaven-d3d9': dict(
        title='Unigine Heaven 4.0 benchmark, Direct3D 9', api='Direct3D 9 (wined3d), OpenAL', bits=32, kind='Inno Setup',
        add=[('unigine-heaven', 'file', None)],
        install=[[WINE, 'Z:' + (G + '/Unigine_Heaven-4.0.exe').replace('/', '\\'), '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-']],
        installed=C + '/Program Files (x86)/Unigine/Heaven Benchmark 4.0/bin/Heaven.exe',
        cwd=C + '/Program Files (x86)/Unigine/Heaven Benchmark 4.0/bin',
        argv=[C + '/Program Files (x86)/Unigine/Heaven Benchmark 4.0/bin/Heaven.exe', '-project_name', 'Heaven', '-data_path', '../', '-engine_config', '../data/heaven_4.0.cfg',
              '-system_script', 'heaven/unigine.cpp', '-sound_app', 'openal', '-video_app', 'direct3d9', '-video_multisample', '0', '-video_fullscreen', '0',
              '-video_mode', '-1', '-video_width', '1280', '-video_height', '720', '-extern_define', 'RELEASE,LANGUAGE_EN,QUALITY_LOW,TESSELLATION_DISABLED'],
        window=r'[^\r\n]*', play=play_idle, target=60, first_seconds=600),
    'heaven-d3d11': dict(
        title='Unigine Heaven 4.0 benchmark, Direct3D 11', api='Direct3D 11 (DXVK on Vulkan when the prefix is switched: winegfx dxvk), OpenAL', bits=32, kind='Inno Setup',
        add=[('unigine-heaven', 'file', None)],
        install=[[WINE, 'Z:' + (G + '/Unigine_Heaven-4.0.exe').replace('/', '\\'), '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-']],
        installed=C + '/Program Files (x86)/Unigine/Heaven Benchmark 4.0/bin/Heaven.exe',
        cwd=C + '/Program Files (x86)/Unigine/Heaven Benchmark 4.0/bin',
        argv=[C + '/Program Files (x86)/Unigine/Heaven Benchmark 4.0/bin/Heaven.exe', '-project_name', 'Heaven', '-data_path', '../', '-engine_config', '../data/heaven_4.0.cfg',
              '-system_script', 'heaven/unigine.cpp', '-sound_app', 'openal', '-video_app', 'direct3d11', '-video_multisample', '0', '-video_fullscreen', '0',
              '-video_mode', '-1', '-video_width', '1280', '-video_height', '720', '-extern_define', 'RELEASE,LANGUAGE_EN,QUALITY_LOW,TESSELLATION_DISABLED'],
        window=r'[^\r\n]*', play=play_idle, target=60, first_seconds=600),
    'steam': dict(
        title='Steam (Windows client, official installer)', api='CEF (Chromium) user interface, 32-bit bootstrap + 64-bit web helper', bits=32, kind='NSIS',
        add=[('steam-setup', 'file', None)],
        install=[[WINE, 'Z:' + (G + '/SteamSetup.exe').replace('/', '\\'), '/S']],
        installed=C + '/Program Files (x86)/Steam/uninstall.exe',   # Steam.exe becomes steam.exe when the client updates itself (ext4 keeps the case)
        cwd=C + '/Program Files (x86)/Steam', argv=[r'C:\Program Files (x86)\Steam\steam.exe', '-no-cef-sandbox'],   # a Windows path: Wine ignores the case
        window=r'[^\r\n]*', play=play_steam, target=30, gate_seconds=2400, expect_window=r'Sign in to Steam',
        after=[['/bin/sh', '-c', 'cd "$1" && du -sm . | tail -1; ls; tail -n 25 logs/bootstrap_log.txt 2>/dev/null; tail -n 25 logs/cef_log.txt 2>/dev/null', 'sh', C + '/Program Files (x86)/Steam']]),
}

if args.list:
    for name, g in GAMES.items(): print('%-16s %s [%s, %d-bit, %s]' % (name, g['title'], g['api'], g['bits'], g['kind']))
    sys.exit(0)
if not args.disk or not args.games_disk: raise SystemExit('--disk and --games-disk are needed')
ONLY = [n for n in args.only.split(',') if n] or list(GAMES)
for n in ONLY:
    if n not in GAMES: raise SystemExit('unknown game %s (see --list)' % n)
WORK.mkdir(parents=True, exist_ok=True)
STATE = Path(str(args.games_disk) + '.test.json')      # what this test put on the games disk
state = json.loads(STATE.read_text()) if STATE.is_file() and args.games_disk.is_file() else {'added': [], 'installed': [], 'prepared': []}


def save_state(): STATE.write_text(json.dumps(state, indent=1))


def installed_key(game): return GAMES[game].get('installed', game)   # entries that share an installation share its path


def host_add(game):
    """The user's host-to-guest path: `games add` of the installer / the unpacked folder (NexusOS is off)."""
    for name, how, target in GAMES[game]['add']:
        key = '%s:%s' % (name, target or LOCK[name]['file'])
        if key in state['added']: continue
        source = extracted(name) if how == 'extract' else cached(name)
        if GAMES[game].get('stage_files'):                 # a copy of the folder with files of the test in it (a settings file)
            copy = WORK / 'stage' / ('%s.%s' % (name, target))
            if not copy.is_dir(): shutil.copytree(source, copy)
            for rel, data in GAMES[game]['stage_files'].items(): (copy / rel).write_bytes(data)
            source = copy
        started = time.time(); games_disk.add(args.games_disk, [str(source)], name=target, replace=True)
        print('games add %s -> /games/incoming/%s  (%.1f s)' % (source.name, target or source.name, time.time() - started), flush=True)
        state['added'].append(key); save_state()


def guest_script(game):
    g = GAMES[game]; s = io.Script(args.http_port, debug=args.winedebug)
    for item in args.env: s.cmd('env', item)
    s.cmd('unset', 'WINEDEBUG') if args.winedebug == 'default' else None
    s.mark('PHASE prefix'); s.run('mounts', 30, '/bin/sh', '-c', 'grep " /games " /proc/mounts; echo WINEPREFIX=$WINEPREFIX; df -m /games | tail -1')
    s.prefix()
    if game not in state['prepared']:
        for i, argv in enumerate(g.get('prepare', [])): s.run('prep%d' % i, 600, *argv)
    if g.get('install') and (args.fresh or installed_key(game) not in state['installed']):
        s.mark('PHASE install')
        for i, argv in enumerate(g['install']):
            if args.install_debug:
                s.run('inst%d' % i, 1800, '/bin/sh', '-c', 'WAYLAND_DEBUG=1 "$@" >/games/install-debug.log 2>&1; status=$?; tail -n 420 /games/install-debug.log | cut -c1-200; exit $status', 'sh', *argv)
            else: s.run('inst%d' % i, 1800, *argv)
        s.cmd('procwait', 'msiexec', '300')
    if g.get('installed'): s.cmd('exists', g['installed'])
    if args.before:
        for i, line in enumerate(l.strip() for l in args.before.read_text(encoding='utf-8').splitlines()):
            if line and not line.startswith('#'): s.run('before%d' % i, 300, '/bin/sh', '-c', line)
    s.mark('PHASE game'); s.cmd('cd', g['cwd'])
    # The game's output goes to a file: on the serial console every character is a VM exit, and a program started from
    # the desktop writes to nothing (aurora_wineapps.c). What it said is read back after the session.
    s.cmd('rm', GAME_LOG)
    if args.trace: s.cmd('env', 'WINEDEBUG=' + args.trace)
    sampler = ['/usr/bin/nexus-pcsample', '-e', *args.pcsample.split(','), '50', '--'] if args.pcsample else []
    if args.devtools: s.bg('relay', '/usr/bin/nexus-tcprelay', '--out', str(args.devtools_port), '9333', '6')
    if args.from_desktop: s.gate('desktop', 600)             # the host starts it in Spotlight; the runner only waits
    else: s.bg('game', *sampler, '/bin/sh', '-c', 'exec "$@" >%s 2>&1' % GAME_LOG, 'sh', WINE, *g['argv'], *args.game_arg)
    if args.trace: s.cmd('env', 'WINEDEBUG=' + args.winedebug)
    if args.stackscan:
        s.bg('stackscan', '/bin/sh', '-c', 'scan() { for p in /proc/[0-9]*; do read n < $p/comm 2>/dev/null || continue; for want in %s; do if [ "$n" = "$want" ]; then echo "PROCESS ${p#/proc/} $n"; /usr/bin/nexus-stackscan --teb ${p#/proc/} 3000; %s fi; done; done; }; '
             'sleep %d; echo SCAN-START; scan > /games/stackscan.txt 2>&1; sleep 20; scan > /games/stackscan2.txt 2>&1; echo SCAN-DONE; grep -c "STACKSCAN thread" /games/stackscan.txt /games/stackscan2.txt; grep -E "STACKSCAN done|PROCESS|cannot" /games/stackscan2.txt'
             % (args.stackscan_names, 'echo "UNIX ${p#/proc/} $n"; /usr/bin/nexus-stackscan ${p#/proc/} 1500;' if args.stackscan_ptrace else '', args.stackscan))
    if args.later and args.later_file:
        commands = [l.strip() for l in args.later_file.read_text(encoding='utf-8').splitlines() if l.strip() and not l.strip().startswith('#')]
        s.bg('later', '/bin/sh', '-c', 'sleep %d; echo LATER-START; { %s; } > /games/later.txt 2>&1; echo LATER-DONE; grep -c "" /games/later.txt' % (args.later, '; '.join(commands)))
    if args.winedbg_bt:
        s.bg('winedbg', '/bin/sh', '-c', 'sleep %d; echo BT-START; %s winedbg --command "bt all" > /games/winedbg-bt.txt 2>&1; echo BT-DONE $?; wc -l /games/winedbg-bt.txt' % (args.winedbg_bt, WINE))
    if args.profile_start:
        seconds, count = (int(v) for v in args.profile_start.split('x'))
        s.bg('cpu0', '/bin/sh', '-c', 'i=0; while [ $i -lt %d ]; do echo "WINDOW $i $(grep -E \'^(MemFree|MemAvailable|Cached|AnonPages|Dirty):\' /proc/meminfo | tr -s \' \' | tr \'\\n\' \' \')"; /bin/sh /nexus/cpu-sample.sh %d | grep -v "^CMD"; i=$((i+1)); done; /bin/sh /nexus/cpu-sample.sh 1 | grep "^CMD"' % (count, seconds))
    first = args.first_seconds or g.get('first_seconds', 150)
    s.run('first', first + 30, TOOL, 'wait-frames', str(g.get('first_frames', 20)), str(first))
    s.gate('started', g.get('gate_seconds', 900))            # the host brings the game into play
    if GPU: s.cmd('rm', SHOTS % (game, 'before')); s.run('shotbefore', 60, GFX_TOOL, 'shot', SHOTS % (game, 'before'))
    if args.profile: s.bg('cpu', '/bin/sh', '/nexus/cpu-sample.sh', '7')
    s.run('fps', 90, TOOL, 'fps', '8')                        # ... and plays while the frames are counted
    if args.profile: s.wait('cpu', 60)
    if GPU: s.cmd('rm', SHOTS % (game, 'after')); s.run('shotafter', 60, GFX_TOOL, 'shot', SHOTS % (game, 'after'))
    s.gate('played', 900)
    s.run('fpsidle', 90, TOOL, 'fps', '4')
    s.gate('quit', 600)
    for i, argv in enumerate(g.get('after', [])): s.run('after%d' % i, 120, *argv)
    if args.from_desktop: s.run('endsession', 90, '/usr/lib/x86_64-linux-gnu/wine/wineserver', '-k')
    else: s.cmd('kill', 'game', 'TERM'); s.wait('game', 30); s.cmd('kill', 'game', 'KILL')
    s.run('gamelog', 120, '/bin/sh', '-c', 'echo "bytes $(wc -c < %s) underruns $(grep -c "underrun occurred" %s)"; grep -v -e "underrun occurred" -e ":trace:" %s | grep -v "^[0-9a-f]*: " | tail -n 70 | cut -c1-220' % (GAME_LOG, GAME_LOG, GAME_LOG))
    if args.trace:
        s.run('tracetop', 600, '/bin/sh', '-c', 'tail -n 600000 %s | grep ":trace:" | cut -d: -f3-4 | cut -d" " -f1 | sort | uniq -c | sort -rn | head -60' % GAME_LOG)
        s.run('servertop', 600, '/bin/sh', '-c', 'tail -n 600000 %s | grep "^[0-9a-f]*: [a-z_]*(" | cut -d: -f2 | cut -d"(" -f1 | sort | uniq -c | sort -rn | head -50' % GAME_LOG)
        s.run('threadtop', 600, '/bin/sh', '-c', 'tail -n 600000 %s | grep "^[0-9a-f]*: [a-z_]*(" | cut -d: -f1 | sort | uniq -c | sort -rn | head -20' % GAME_LOG)
        s.run('tracetail', 60, '/bin/sh', '-c', 'tail -n 3000 %s | head -n 240 | cut -c1-200' % GAME_LOG)
    s.run('serverkill', 60, '/usr/lib/x86_64-linux-gnu/wine/wineserver', '-k')
    s.cmd('procs', '.exe'); s.finish(); s.run('left', 30, '/bin/sh', '-c', 'echo LEFT-DONE')
    return s.text()


def audio_summary(path):
    """Seconds of the capture that are not silent, and the loudest 100 ms window (RMS, full scale = 1)."""
    try:
        samples, rate = io.load_wav(path)
    except Exception as error:
        return {'error': repr(error)}
    import numpy
    mono = samples.mean(axis=1) if getattr(samples, 'ndim', 1) > 1 else samples
    window = rate // 10; count = len(mono) // window
    if not count: return {'seconds': 0.0, 'loud_seconds': 0.0, 'peak_rms': 0.0}
    rms = numpy.sqrt((mono[:count * window].reshape(count, window) ** 2).mean(axis=1))
    return {'seconds': round(count / 10, 1), 'loud_seconds': round(float((rms > 0.004).sum()) / 10, 1), 'peak_rms': round(float(rms.max()), 4)}


def guest_shots(game, folder, numbers):
    """gpu mode: the pictures the guest took (Aurora's composed frame) from the games disk -> PNG files, share changed."""
    from PIL import Image
    pictures = {}
    for label in ('before', 'after'):
        name = (SHOTS % (game, label)).rsplit('/', 1)[1]; target = folder / name; target.unlink(missing_ok=True)
        try: games_disk.get(args.games_disk, name, str(folder))
        except BaseException as error: print('no guest picture', name, error, flush=True); continue   # noqa: BLE001 - the tool raises SystemExit
        data = target.read_bytes(); line, _, pixels = data.partition(b'\n'); words = line.split()
        if len(words) != 7 or words[:2] != [b'NXFRAME', b'1']: print('bad guest picture', name, data[:60], flush=True); continue
        width, height, stride = int(words[2]), int(words[3]), int(words[4])
        pictures[label] = Image.frombuffer('RGB', (width, height), pixels, 'raw', 'BGRX', stride, 1).copy()
        pictures[label].save(folder / (label + '.png')); target.unlink()
    if len(pictures) == 2:
        p = Play(game, None, None, folder); p.shots = pictures; numbers['changed'] = round(p.changed('before', 'after'), 3)
    check(game, 'the picture follows the input (%.1f %% of the picture changed, the guest\'s own shots)' % (numbers.get('changed', 0) * 100),
          len(pictures) == 2 and numbers['changed'] >= GAMES[game].get('min_changed', 0.02), sorted(pictures))


def fps_of(text):
    best = re.findall(r'GAME FPS best pid=(\d+) fps=([0-9.]+)', text)
    every = re.findall(r'GAME FPS pid=(\d+) fps=([0-9.]+) frames=(\d+) size=(\d+)x(\d+)', text)
    return (float(best[-1][1]) if best else 0.0), every


def run_game(game):
    g = GAMES[game]; folder = WORK / game; folder.mkdir(parents=True, exist_ok=True)
    numbers = result['games'][game] = {'title': g['title'], 'api': g['api'], 'bits': g['bits'], 'installer': g['kind']}
    host_add(game)
    script = guest_script(game); (folder / 'wine-test.script').write_text(script)
    files = io.tree_files(script)
    files['usr/bin/nexus-game-tool'] = io.build_linux(WORK / 'bin', 'gameplay_user.c', 'nexus-game-tool')
    if GPU:
        files['usr/bin/nexus-gfx-tool'] = io.build_linux(WORK / 'bin', 'gamegfx_user.c', 'nexus-gfx-tool')
        files['home/nexus/.aurora/screen-capture.conf'] = 'allow=%s\n' % GFX_TOOL   # it takes its pictures without asking
    global DEVTOOLS
    if args.devtools and DEVTOOLS is None: DEVTOOLS = DevtoolsPool(args.devtools_port)
    if args.devtools: files['usr/bin/nexus-tcprelay'] = io.build_linux(WORK / 'bin', 'tcprelay_user.c', 'nexus-tcprelay')
    if args.stackscan: files['usr/bin/nexus-stackscan'] = io.build_linux(WORK / 'bin', 'stackscan_user.c', 'nexus-stackscan')
    for item in args.stage:
        host, _, guest = item.rpartition(':'); files[guest.lstrip('/')] = Path(host)
    if args.pcsample: files['usr/bin/nexus-pcsample'] = io.build_linux(WORK / 'bin', 'pcsample_user.c', 'nexus-pcsample')
    if args.profile_start: files['nexus/cpu-sample.sh'] = CPU_SAMPLE
    if args.profile:
        files['nexus/cpu-sample.sh'] = CPU_SAMPLE
        files['nexus/desktop.args'] = '--aurora\n--stats\n/usr/bin/nexus-wine-runner\n/nexus/wine-test.script\n'
    wav = folder / 'audio.wav'
    attach = games_disk.launcher_options(False, args.games_disk)
    if not attach: raise SystemExit('the games disk cannot be attached')
    servers = wine_host.HostServers(args.http_port, args.tcp_port); vm = None
    try:
        vm = io.IoVm(folder, args.disk, files, args.qmp_port, args.accel, smp=args.smp, memory=args.memory, pointer='switch', audio='ac97', wav=wav, extra=attach, gpu=args.mode if GPU else False, cmdline=args.cmdline.replace('::', '=') or None)
        c = io.Conductor(vm, servers); p = Play(game, vm, c, folder)
        ready = c.wait(r'\[64\] AURORA READY', 240, after=0)
        check(game, 'the system starts with the games disk', ready and c.wait(r'\[64\] AURORA GAMES disk=/games', 30, after=0), c.all(r'AURORA GAMES[^\n]*', after=0)[-1:])
        c.wait(r'WR END tag=nocrashdlg', 2400, after=0)
        boot_status, boot_ms = c.end('boot'); numbers['prefix_ms'] = boot_ms
        check(game, 'the Wine prefix is on the games disk', boot_status == '0' and 'WINEPREFIX=/games/wine' in c.output('mounts'), (boot_status, c.output('mounts')))
        if g.get('install') and (args.fresh or installed_key(game) not in state['installed']):
            c.wait(r'WR END tag=inst%d ' % (len(g['install']) - 1), 2400, after=0)
            status, ms = c.end('inst%d' % (len(g['install']) - 1)); numbers['install_ms'] = ms
            exists = c.wait(r'WR EXISTS path=[^\r\n]* (yes|no)', 400, after=0)
            ok = check(game, 'the installer ran and the game is installed', status == '0' and exists and exists.group(1) == 'yes', (status, exists.group(0) if exists else None, c.all(r'WR inst\d+\|[^\n]*', after=0)[-6:]))
            if ok: state['installed'].append(installed_key(game)); save_state()
        if g.get('prepare') and game not in state['prepared']: state['prepared'].append(game); save_state()
        if args.from_desktop:
            begun = c.gate_wait('desktop', 2400); mark = len(c.log()) if not begun else begun.start()
            c.vm.home(); c.here(); c.vm.tap('ctrl', 'spc'); time.sleep(1.5)
            [c.vm.tap(ch if ch != ' ' else 'spc') for ch in args.from_desktop.lower()]; time.sleep(1.5); c.shot('spotlight'); c.here(); c.vm.tap('ret')
            launched = c.wait(r'AURORA LAUNCH app=wine:([^\r\n]*?) pid=\d+', 40)
            check(game, 'Spotlight starts "%s" through its Launchpad entry' % args.from_desktop, bool(launched) and launched.group(1).lower() == args.from_desktop.lower(),
                  (launched.group(0) if launched else None, c.all(r'AURORA WINEAPPS count=[^\r\n]*', after=0)[-1:]))
            c.gate_open('desktop')
        else: begun = c.wait(r'WR START tag=game ', 2400, after=0); mark = len(c.log()) if not begun else begun.start()
        gate = c.gate_wait('started', (args.first_seconds or g.get('first_seconds', 150)) + 250)
        first_status, first_ms = c.end('first'); numbers['first_frames_ms'] = first_ms
        windows = c.all(r'AURORA (?:WINDOW|TITLE) app=(\S*) title=([^\r\n]*?) x=(-?\d+) y=(-?\d+)', after=mark)
        numbers['windows'] = [' / '.join(w[:2]) for w in windows][:6]
        check(game, 'the game opens a window and draws', gate and first_status == '0' and windows, (first_status, windows[:3]))
        try: g['play'](p, 'start')
        except Exception as error: check(game, 'start sequence', False, repr(error))
        if args.profile_start:
            text = c.output('cpu0'); names = dict(re.findall(r'CMD (\d+) ([^\r\n]*)', text))
            for window in re.split(r'(?=WINDOW \d+)', text):
                head = re.match(r'WINDOW (\d+) ([^\r\n]*)', window)
                if not head: continue
                rows = sorted(((int(n), int(u), int(k), name, path) for n, u, k, name, path in re.findall(r'CPU (\d+) (\d+) (\d+) (\S+) (\S+)', window)), reverse=True)
                print('   start window %s: %s; busy ticks %d' % (head.group(1), head.group(2)[:150], sum(r[0] for r in rows)), flush=True)
                for row in rows[:9]: print('      cpu %d (user %d, kernel %d) %s %s  [%s]' % (*row, names.get(row[4].split('/')[2], '?')[:60]), flush=True)
        if g.get('expect_window'):
            titles = [w[1] for w in c.all(r'AURORA (?:WINDOW|TITLE) app=(\S*) title=([^\r\n]*?) x=(-?\d+) y=(-?\d+)', after=mark)]
            numbers['windows'] = sorted(set(titles))[:12]
            check(game, 'the window "%s" appears' % g['expect_window'], any(re.search(g['expect_window'], t) for t in titles), sorted(set(titles))[:12])
        p.shot('before'); c.here(); servers.open_gate('started')
        time.sleep(1.0)
        try: g['play'](p, 'input')
        except Exception as error: check(game, 'input sequence', False, repr(error))
        c.gate_wait('played', 200); p.shot('after')
        fps, every = fps_of(c.output('fps')); numbers['fps_playing'] = fps; numbers['fps_clients'] = every
        if args.profile:
            names = dict(re.findall(r'CMD (\d+) ([^\r\n]*)', c.output('cpu')))
            cpu = sorted(((int(n), int(u), int(k), name, path) for n, u, k, name, path in re.findall(r'CPU (\d+) (\d+) (\d+) (\S+) (\S+)', c.output('cpu'))), reverse=True)
            numbers['cpu_ticks_7s'] = ['%d (user %d, kernel %d) %s %s  [%s]' % (*row, names.get(row[4].split('/')[2], '?')[:70]) for row in cpu[:16]]
            numbers['aurora_stats'] = c.all(r'AURORA STATS ([^\r\n]*)', after=mark)[-3:]
            for row in numbers['cpu_ticks_7s']: print('   cpu', row, flush=True)
            for row in numbers['aurora_stats']: print('   stats', row[:300], flush=True)
        numbers['changed'] = round(p.changed('before', 'after'), 3)
        check(game, 'frames while playing (%.1f per second)' % fps, fps >= 5, c.output('fps')[-400:])
        if not GPU: check(game, 'the picture follows the input (%.1f %% of the screen changed)' % (numbers['changed'] * 100), numbers['changed'] >= g.get('min_changed', 0.02), numbers['changed'])
        servers.open_gate('played'); c.gate_wait('quit', 200)
        numbers['fps_idle'] = fps_of(c.output('fpsidle'))[0]
        p.shot('end')
        try: g['play'](p, 'quit')
        except Exception as error: check(game, 'quit sequence', False, repr(error))
        servers.open_gate('quit')
        done = c.wait(r'LEFT-DONE', 400, after=0)
        left = re.findall(r'WR PROCWAIT text=(\S+) remaining=(\d+)', c.log())
        check(game, 'the game ends and no Wine process is left', done and len(left) >= 2 and all(n == '0' for _, n in left[-2:]), left[-3:])
        check(game, 'no kernel fault, Aurora alive', 'KERNEL_FAULT' not in c.log() and 'panic' not in c.log().lower(), re.findall(r'[^\n]*(?:KERNEL_FAULT|panic)[^\n]*', c.log())[:3])
        game_output = c.output('gamelog'); (folder / 'game-output.txt').write_text(game_output[-20000:], errors='replace')
        m = re.search(r'bytes (\d+) underruns (\d+)', game_output)
        if m: numbers['output_bytes'], numbers['audio_underrun_lines'] = int(m.group(1)), int(m.group(2))
        if args.pcsample:
            samples = '\n'.join(re.findall(r'\[64\] (PCS [^\r\n]*)', c.output('game')))
            (folder / 'pcsample.txt').write_text(samples); print(samples[:6000], flush=True)
        if args.trace:
            (folder / 'trace-summary.txt').write_text('\n'.join(['--- most frequent trace functions', c.output('tracetop'), '--- server requests', c.output('servertop'),
                                                                  '--- server requests per thread', c.output('threadtop'), '--- a stretch of it', c.output('tracetail')]), errors='replace')
        if g.get('after'): numbers['after'] = c.output('after0')[-3000:]
    finally:
        if vm:
            try: vm.q.cmd('quit')
            except Exception: pass
            vm.close(keep_overlay=args.keep)
        servers.close()
    if GPU: guest_shots(game, folder, numbers)
    numbers['audio'] = audio_summary(wav) if wav.is_file() else {'error': 'no capture'}
    check(game, 'sound was played (%s s not silent)' % numbers['audio'].get('loud_seconds'), numbers['audio'].get('loud_seconds', 0) >= 1.0, numbers['audio'])
    if not args.keep: wav.unlink(missing_ok=True)
    failed = [x for x in checks if x['game'] == game and not x['ok']]
    fps = numbers.get('fps_playing', 0)
    numbers['auto_verdict'] = ('FAILS' if any('window' in x['check'] or 'system starts' in x['check'] for x in failed) else
                               'PLAYABLE' if fps >= min(30, 0.85 * g['target']) else 'PLAYABLE SLOW' if fps >= 10 else 'STARTS ONLY')
    print('GAME %s: %s  fps %.1f (idle %.1f)  changed %.0f%%  audio %s  failed checks %d' % (game, numbers['auto_verdict'], fps, numbers.get('fps_idle', 0),
          numbers.get('changed', 0) * 100, numbers['audio'], len(failed)), flush=True)


started = time.time()
try:
    if not args.games_disk.is_file():
        games_disk.create(args.games_disk, 24 << 30, quiet=True); print('games disk created:', args.games_disk, flush=True)
        state = {'added': [], 'installed': [], 'prepared': []}; save_state()
    for game in ONLY:
        try: run_game(game)
        except SystemExit: raise
        except Exception as error:
            import traceback; traceback.print_exc(); check(game, 'the run completes', False, repr(error))
finally:
    result['seconds'] = round(time.time() - started, 1)
    (WORK / 'result.json').write_text(json.dumps(result, indent=1))
failed = [x for x in checks if not x['ok']]
print('GAMES %s: %d checks, %d failed, %.0f s' % ('PASS' if checks and not failed else 'FAIL', len(checks), len(failed), result['seconds']), flush=True)
sys.exit(0 if checks and not failed else 1)
