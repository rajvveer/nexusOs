"""Wine's Wayland driver: clipboard and file drag and drop (arch/x86_64/winewayland_clipboard.c in out/winewayland.so)
between Wine Notepad, Chrome and an X11 program, driven like a user.

python -I tests/test_aurora_wine_clipboard.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N] [--port 9241]

The desktop disk (read only; Wine 10.0 from wine_install.py, Chrome, Xwayland) boots with this tree's winewayland.so,
Aurora, /bin/xwmtest (an X11 client owning or reading CLIPBOARD) and /bin/wdndtest (a Wayland drag source) staged in a
qcow2 overlay. A script starts Wine Notepad on the Wayland driver (no DISPLAY), Chrome on a page with a text box (served
by this test), an X11 window (xwmtest xclip) and the drag source (wdndtest):
  (Chrome on workspace 2, the X11 window on 3, Notepad and the drag source on 1: Super+N switches = the focus changes)
  drop: drag a file (text/uri-list) from the Wayland window onto Notepad -> WM_DROPFILES, Notepad opens drop.txt;
  X11 -> Wine: the X11 window takes CLIPBOARD while focused (Aurora shares it only then), Ctrl+V in Notepad pastes it;
  Wine -> X11: typing, Ctrl+A, Ctrl+C in Notepad is what the X11 window reads when it gets the focus again;
  Wine -> Chrome: Ctrl+V in Chrome's text box pastes Notepad's text (the page reports it);
  Chrome -> Wine: text copied in Chrome, pasted in Notepad, copied again: X11 reads "from chrome";
no kernel or user fault.
"""
from pathlib import Path
import http.server
import json
import re
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import nexus_paths  # noqa: E402
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp', '--port'))]
WORK = Path(positional[0]) if positional else nexus_paths.runs('wineclip')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else nexus_paths.test_disk()   # a writable copy: staged in place
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
PORT = int(argv[argv.index('--port') + 1]) if '--port' in argv else 9241
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:600]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


PAGE = b'''<!doctype html><html><head><title>Clipboard test</title></head><body style="margin:0;background:#eee">
<textarea id=t style="width:96vw;height:80vh;font-size:28px" autofocus></textarea>
<script>
const t = document.getElementById('t');
t.addEventListener('input', () => { document.title = 'V:' + t.value.replace(/\\s+/g, ' '); fetch('/report', {method: 'POST', body: JSON.stringify({value: t.value})}); });
</script></body></html>'''
pasted = []
class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self):
        self.send_response(200); self.send_header('content-type', 'text/html'); self.send_header('content-length', str(len(PAGE))); self.end_headers(); self.wfile.write(PAGE)
    def do_POST(self):
        body = self.rfile.read(int(self.headers.get('content-length', 0)))
        try: pasted.append(json.loads(body).get('value', ''))
        except ValueError: pass
        self.send_response(204); self.end_headers()
server = http.server.ThreadingHTTPServer(('127.0.0.1', PORT), Handler); threading.Thread(target=server.serve_forever, daemon=True).start()

SCRIPT = r'''#!/bin/sh
D=/home/nexus/wc
export WINEDEBUG=-all
unset DISPLAY
( /home/nexus/Applications/chrome/opt/google/chrome/chrome --ozone-platform=wayland --disable-gpu --no-first-run --user-data-dir=/tmp/wc-chrome \
    --window-size=900,500 http://10.0.2.2:%d/ 2>/dev/null ) &
( cd $D; wine notepad 2>&1 ) &
while ! pgrep -f notepad.exe >/dev/null; do sleep 2; done
sleep 25
echo "[64] WCTEST NOTEPAD UP"
( /bin/xwmtest xclip "from the X11 app" 1500 ) &
sleep 15
timeout 150 /bin/wdndtest drag file:///home/nexus/wc/drop.txt
while true; do sleep 5; echo "[64] WCTEST HISTORY $(/bin/aurora-app ctl clipboard-history | head -2 | tr '\n' ' ')"; done
''' % PORT

WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'bin/xwmtest': OUT / 'xwm_test_user.elf',
                                    'bin/wdndtest': OUT / 'wdnd_user.elf', 'usr/lib/x86_64-linux-gnu/wine/x86_64-unix/winewayland.so': OUT / 'winewayland.so',
                                    'home/nexus/wc/drop.txt': b'dropped file content\r\n', 'home/nexus/wc/test.sh': SCRIPT.encode(),
                                    'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/wc/test.sh\n'})
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay)


def windows():
    found = {}
    for m in re.finditer(r'AURORA (?:WINDOW|TITLE) app=(\S+) title=([^\n]*?) x=(-?\d+) y=(-?\d+)', vm.text()): found[m.group(1)] = (m.group(2), int(m.group(3)), int(m.group(4)))
    return found


def chord(*keys):
    for k in keys[:-1]: vm.key(k, True)
    vm.tap(keys[-1])
    for k in reversed(keys[:-1]): vm.key(k, False)
    time.sleep(.5)


try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    # one workspace each (Super+Shift+N moves the focused window): Chrome 2, the X11 window 3; Notepad + the drag source 1
    ch = vm.wait(r'AURORA WINDOW app=(\S*chrom\S*) title=[^\n]* x=(-?\d+) y=(-?\d+)', seconds=300, fail=None); time.sleep(4)
    vm.goto(int(ch.group(2)) + 300, int(ch.group(3)) + 200) if ch else None; time.sleep(.3); vm.click(); time.sleep(.5); chord('meta_l', 'shift', '2'); time.sleep(1)
    np = vm.wait(r'AURORA WINDOW app=(\S*notepad\S*) title=[^\n]* x=(-?\d+) y=(-?\d+)', seconds=600, fail=None); time.sleep(3)
    xw = vm.wait(r'AURORA WINDOW app=\S*title=xclip x=(-?\d+) y=(-?\d+)|XCLIP READY', seconds=120, fail=None); time.sleep(3)
    xr = seen(vm, r'XCLIP READY', 0, 30); chord('meta_l', 'shift', '3'); time.sleep(1)
    dd = vm.wait(r'AURORA WINDOW app=nexus.wdndtest title=[^\n]* x=(-?\d+) y=(-?\d+)', seconds=120, fail=None); time.sleep(2)
    check('Wine Notepad (Wayland driver), Chrome, the X11 window and the drag source are up', np and ch and xr and dd, (bool(np), bool(ch), bool(xr), bool(dd)))
    vm.shot('start')
    nx, ny = int(np.group(2)), int(np.group(3)); dx, dy = int(dd.group(1)), int(dd.group(2))
    np_text = (nx + 700, ny + 400)   # Notepad's edit area, right of the drag source window
    # ---- drop a file from the Wayland window onto Notepad
    mark = len(vm.text())
    vm.goto(dx + 160, dy + 100); time.sleep(.4); vm.button('left', True); time.sleep(.5)
    sx, sy = dx + 160, dy + 100; tx, ty = np_text
    for i in range(1, 21): vm.goto(sx + (tx - sx) * i // 20, sy + (ty - sy) * i // 20); time.sleep(.08)
    time.sleep(.6); vm.button('left', False)
    send = seen(vm, r'WDNDTEST SEND type=text/uri-list', mark, 20); drop = seen(vm, r'WINE CLIPBOARD DROPPED hwnd=(\S+)', mark, 20)
    title = seen(vm, r'AURORA TITLE app=\S*notepad\S* title=drop[^\n]*Notepad', mark, 30); time.sleep(1); vm.shot('dropped')
    check('a file dragged from a Wayland window onto Notepad: WM_DROPFILES, Notepad opens drop.txt', send and drop and title, (bool(send), drop and drop.group(0), title and title.group(0)))
    # ---- X11 -> Wine, Wine -> X11
    mark = len(vm.text()); chord('meta_l', '3'); time.sleep(2)
    xs = seen(vm, r'XCLIP SET from the X11 app', 0, 20); chord('meta_l', '1'); time.sleep(1.5)   # (it took CLIPBOARD when it first got the focus)
    vm.goto(*np_text); time.sleep(.3); vm.click(); time.sleep(1.5)
    imp = seen(vm, r'WINE CLIPBOARD IMPORTED type=(\S+) bytes=16 ', 0, 20)   # imported whenever Notepad got the focus
    chord('ctrl', 'a'); chord('ctrl', 'v'); time.sleep(.5); vm.type(' and Wine'); time.sleep(.3); chord('ctrl', 'a'); chord('ctrl', 'c')
    exp = seen(vm, r'WINE CLIPBOARD EXPORTED seq=\d+ text=1', mark, 20); time.sleep(1); vm.shot('notepad-copied')
    mark2 = len(vm.text()); chord('meta_l', '3'); xg = seen(vm, r'XCLIP GET ([^\n]*)', mark2, 20); chord('meta_l', '1'); time.sleep(1)
    check('X11 -> Wine: the X11 window\'s copy is imported when Notepad gets the focus (Ctrl+V pastes it)', xs and imp, (bool(xs), imp and imp.group(0)))
    check('Wine -> X11: Notepad\'s copy is what the X11 program reads', exp and xg and xg.group(1).strip() == 'from the X11 app and Wine', (exp and exp.group(0), xg and xg.group(0)))
    # ---- Wine -> Chrome
    chord('meta_l', '2'); time.sleep(2); vm.goto(int(ch.group(2)) + 300, int(ch.group(3)) + 200); time.sleep(.3); vm.click()   # inside the page's text box
    time.sleep(1); chord('ctrl', 'a'); chord('ctrl', 'v')
    ct = seen(vm, r'AURORA TITLE app=google-chrome title=V:from the X11 app and Wine', mark, 20)   # the page shows the text box's content in its title
    vm.shot('chrome-pasted')
    check('Wine -> Chrome: Ctrl+V in Chrome pastes Notepad\'s text', ct or any('from the X11 app and Wine' in p for p in pasted), (pasted[-3:], re.findall(r'AURORA TITLE app=google-chrome[^\n]*', vm.text()[mark:])[-3:]))
    # ---- Chrome -> Wine
    chord('ctrl', 'a'); vm.type('from chrome'); time.sleep(.5); chord('ctrl', 'a'); chord('ctrl', 'c'); time.sleep(1)
    mark = len(vm.text()); chord('meta_l', '1'); time.sleep(1.5); vm.goto(*np_text); time.sleep(.3); vm.click(); time.sleep(1.5)
    imp2 = seen(vm, r'WINE CLIPBOARD IMPORTED type=(\S+) bytes=11', mark, 20)
    chord('ctrl', 'a'); chord('ctrl', 'v'); time.sleep(.5); chord('ctrl', 'a'); chord('ctrl', 'c'); time.sleep(1)
    mark2 = len(vm.text()); chord('meta_l', '3'); xg2 = seen(vm, r'XCLIP GET ([^\n]*)', mark2, 20); vm.shot('chrome-wine')
    check('Chrome -> Wine: Chrome\'s copy is pasted in Notepad (and copied on to X11)', imp2 and xg2 and xg2.group(1).strip() == 'from chrome', (imp2 and imp2.group(0), xg2 and xg2.group(0)))
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True); server.shutdown()
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
