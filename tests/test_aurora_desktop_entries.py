"""Installed applications in Spotlight and Launchpad (arch/x86_64/aurora_wineapps.c, desk3b: app3b's desktop gap - apt /
flatpak / ~/.local .desktop entries were not listed, only Aurora's apps and Wine programs).

python -I tests/test_aurora_desktop_entries.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; a qcow2 overlay holds this tree's desktop.elf, aurora-app and test entries) boots with
/usr/share/applications/nexus-hello.desktop ("Hello Calculator": Exec=/bin/aurora-app calculator %U, Icon=nexus-hello =
a 48x48 PNG in /usr/share/icons/hicolor) plus entries that must stay out: NoDisplay=true, Terminal=true, OnlyShowIn=GNOME;,
a TryExec that does not exist, and one named like a built-in app ("Calculator"); and ~/.local/share/applications/
nexus-mine.desktop ("My Notes Tool", Exec=/bin/aurora-app notes). Ctrl+Space lists them (AURORA DESKTOP ENTRIES), typing
"hello" + Enter starts it (AURORA LAUNCH app=desktop:Hello Calculator, the Calculator window), its icon is drawn; an
entry's program gets the rootless X display (DISPLAY, when Aurora offers one) besides WAYLAND_DISPLAY: the output of such a
program goes nowhere, so the probe opens Notes on a file named after the two; no kernel or user fault.
"""
from pathlib import Path
import io
import re
import struct
import sys
import time
import zlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else desk_vm.nexus_paths.runs('desktop_entries')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(desk_vm.nexus_paths.desk_source())
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:400]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


def png(size, rgb):   # a plain RGB PNG (no PIL needed)
    raw = b''.join(b'\0' + bytes(rgb) * size for _ in range(size))
    def chunk(kind, data): return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xFFFFFFFF)
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', size, size, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(raw)) + chunk(b'IEND', b'')


def entry(name, exec_, extra=''):
    return ('[Desktop Entry]\nType=Application\nName=%s\nExec=%s\n%s' % (name, exec_, extra)).encode()


ENTRIES = {
    'usr/share/applications/nexus-hello.desktop': entry('Hello Calculator', '/bin/aurora-app calculator %U', 'Icon=nexus-hello\nCategories=Utility;\n'),
    'usr/share/applications/nexus-hidden.desktop': entry('Hidden Helper', '/bin/aurora-app notes', 'NoDisplay=true\n'),
    'usr/share/applications/nexus-term.desktop': entry('Terminal Tool', '/usr/bin/top', 'Terminal=true\n'),
    'usr/share/applications/nexus-gnome.desktop': entry('Gnome Only Tool', '/bin/aurora-app notes', 'OnlyShowIn=GNOME;\n'),
    'usr/share/applications/nexus-tryexec.desktop': entry('Missing Program', '/usr/bin/nexus-not-installed', 'TryExec=nexus-not-installed\n'),
    'usr/share/applications/nexus-dup.desktop': entry('Calculator', '/bin/aurora-app calculator'),
    'home/nexus/.local/share/applications/nexus-mine.desktop': entry('My Notes Tool', '/bin/aurora-app notes'),
    'usr/share/icons/hicolor/48x48/apps/nexus-hello.png': png(48, (0x20, 0xA0, 0x60)),
    'usr/share/applications/nexus-xenv.desktop': entry('Xenv Probe', '/bin/sh /home/nexus/xenv.sh'),
    'home/nexus/xenv.sh': b'f="/tmp/xenv ${DISPLAY#:} $WAYLAND_DISPLAY .txt"\necho probe > "$f"\nexec /bin/aurora-app notes "$f"\n',   # FAT names have no colon
}
WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'nexus/desktop.args': b'--aurora\n', **ENTRIES})
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay)
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300); time.sleep(4)
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('spc'); vm.key('ctrl', False)
    listed = seen(vm, r'AURORA DESKTOP ENTRIES count=(\d+) names=([^\n]*)', 0, 30)
    names = listed.group(2).split('|') if listed else []
    left_out = [n for n in ('Hidden Helper', 'Terminal Tool', 'Gnome Only Tool', 'Missing Program', 'Calculator') if n in names]
    check('Spotlight lists the installed applications (/usr/share and ~/.local entries)', 'Hello Calculator' in names and 'My Notes Tool' in names, names[:20])
    check('hidden, terminal, other-desktop, missing-program and built-in-named entries stay out', listed and not left_out, left_out)
    time.sleep(1); vm.type('hello calc'); time.sleep(1.2); vm.shot('spotlight-hello'); vm.tap('ret')
    launch = seen(vm, r'AURORA LAUNCH app=desktop:Hello Calculator pid=(\d+)', mark, 30)
    window = seen(vm, r'AURORA WINDOW app=nexus.calculator title=[^\n]*', mark, 90)
    check('Enter starts it through its Exec line (field codes dropped): the Calculator window', launch and window, (launch and launch.group(0), window and window.group(0)))
    icon = re.search(r'AURORA WINEAPPS ICON app=Hello Calculator size=48 file=/usr/share/icons/hicolor/48x48/apps/nexus-hello.png', vm.text())
    check('its icon comes from /usr/share/icons/hicolor', icon, re.findall(r'[^\n]*WINEAPPS ICON[^\n]*', vm.text())[:4])
    time.sleep(2); vm.shot('calculator')
    # an X11-only program started from an entry finds Aurora's rootless X display when it is offered (app3b's gap)
    mark = len(vm.text()); vm.key('ctrl', True); vm.tap('spc'); vm.key('ctrl', False); time.sleep(1.5); vm.type('xenv'); time.sleep(1.2); vm.tap('ret')
    probe = seen(vm, r'AURORA WINDOW app=nexus\.notes title=xenv (\S*) (\S*) \.txt', mark, 60)
    offered = re.search(r'DISPLAY=(:\d+) waits for X clients', vm.text())
    check('an entry\'s program gets DISPLAY of the rootless X server when offered (and WAYLAND_DISPLAY)',
          probe and probe.group(2) == 'wayland-0' and probe.group(1) == (offered.group(1)[1:] if offered else ''), (probe and probe.group(0), offered and offered.group(0)))
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
