"""Aurora's Network app on Wi-Fi (arch/x86_64/aurora_wifi.c) against a virtual access point: net2's radios
(/proc/sys/net/nexus/wifi_sim, arch/x86_64/wifi.c) with Debian's hostapd (WPA2-PSK "NexusNet" on wlan1) and wpa_supplicant
on wlan0, on the desktop disk.

python -I tests/test_aurora_wifi.py [WORK] [--disk DESKTOP64.img] [--cache DIR] [--tcg] [--smp N]

The desktop disk is used read only: a qcow2 overlay gets this tree's desktop.elf/aurora-app and its root services, the
Wi-Fi programs and libraries of wifi-lock.json (extracted from the verified .debs of --cache, default
D:\\nexustest\\pkgs\\wifi, into /usr/lib/nexus-wifitest with LD_LIBRARY_PATH: the disk's own libraries stay untouched;
wpa_supplicant also as /usr/sbin/, where nexus-netd looks) and two scripts:
  as root, where the desktop starts its network service (/usr/libexec/nexus-netd): two radios and hostapd on wlan1, which
  the desktop user may not set up, then the real nexus-netd;
  as the desktop's application (the desktop user, no capabilities): `aurora-app network --wifi scan`, then `connect
  NexusNet PASSPHRASE` (the Network app's own code; nexus-netd runs wpa_supplicant and the test administrator
  approves network changes through Aurora's authentication dialog) and the Network window.
A wrong passphrase first must not connect; the right one must, and `connect` must name the security in use (WPA2). The
window opens on its Wi-Fi page; the test checks what the page shows ("[64] AURORA WIFI PAGE ... state=COMPLETED
ssid=NexusNet") and the screenshot (the green badge of the connected network).
Own ports (desk_vm NEXUS_DESK_PORTS); no host network fixture.
"""
from pathlib import Path, PurePosixPath
import importlib.util
import json
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402
import aurora_network_auth as admin  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp', '--cache'))]
WORK = Path(positional[0]) if positional else desk_vm.nexus_paths.runs('wifi')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(desk_vm.nexus_paths.desk_source())
CACHE = Path(argv[argv.index('--cache') + 1]) if '--cache' in argv else Path(r'D:\nexustest\pkgs\wifi')
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:400]), flush=True)


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


def wifi_files():
    """The programs and libraries of wifi-lock.json, from the cached .debs (each checked against the lock first)."""
    ai = module('wifi_ai', ROOT / 'arch/x86_64/apps_install.py'); wi = module('wifi_wi', ROOT / 'arch/x86_64/wine_install.py')
    lock = json.loads((ROOT / 'arch/x86_64/wifi-lock.json').read_text()); files = {}
    for p in lock['packages']:
        deb = CACHE / p['filename']
        if wi.sha256(deb.read_bytes()) != p['sha256']: raise SystemExit('cache mismatch ' + p['filename'])
        with ai.open_payload(p, deb) as archive:
            for m in archive:
                name = ai.safe_member(m.name)
                base = PurePosixPath(name).name
                if not m.isfile(): continue
                if name.endswith(('sbin/hostapd', 'sbin/hostapd_cli', 'sbin/wpa_supplicant', 'sbin/wpa_cli', 'sbin/iw')) or ('/lib/' in '/' + name and '.so' in base):
                    files['usr/lib/nexus-wifitest/' + base] = archive.extractfile(m).read()
    return files


def soname_copies(files):
    """libfoo.so.1.2.3 -> also libfoo.so.1 (the soname the programs ask for)."""
    out = dict(files)
    for path, data in files.items():
        base = path.rsplit('/', 1)[1]; m = re.match(r'(.+\.so\.\d+)\.', base)
        if m: out.setdefault(path.rsplit('/', 1)[0] + '/' + m.group(1), data)
    return out


ROOT_SCRIPT = r'''#!/bin/sh
L=/usr/lib/nexus-wifitest; PATH=/usr/sbin:/usr/bin:/sbin:/bin; export PATH
echo "add 2" > /proc/sys/net/nexus/wifi_sim; echo "WIFITEST sim $(tr '\n' ' ' < /proc/sys/net/nexus/wifi_sim | cut -c1-200)"
printf 'interface=wlan1\ndriver=nl80211\nctrl_interface=/tmp/hostapd\nssid=NexusNet\nhw_mode=g\nchannel=1\nwpa=2\nwpa_passphrase=correct horse battery\nwpa_key_mgmt=WPA-PSK\nrsn_pairwise=CCMP\n' > /tmp/hostapd.conf
{
LD_LIBRARY_PATH=$L $L/hostapd -B -f /tmp/hostapd.log /tmp/hostapd.conf
i=0; while ! grep -q AP-ENABLED /tmp/hostapd.log 2>/dev/null && [ $i -lt 60 ]; do sleep 1; i=$((i + 1)); done
grep -q AP-ENABLED /tmp/hostapd.log && echo "WIFITEST AP-ENABLED" || { echo "WIFITEST AP FAILED"; tail -5 /tmp/hostapd.log; }
} &
exec $L/nexus-netd
'''
SCRIPT = r'''#!/bin/sh
i=0; seen=
while [ -z "$seen" ] && [ $i -lt 40 ]; do seen=$(/bin/aurora-app network --wifi scan 2>&1 | grep '^NexusNet'); sleep 1; i=$((i + 1)); done
echo "WIFITEST scan: $seen"
echo "WIFITEST wrong: $(/bin/aurora-app network --wifi connect NexusNet 'not the passphrase' 2>&1 | tail -1)"
sleep 2; echo "WIFITEST after-wrong: $(/bin/aurora-app network --wifi status 2>&1 | tr '\n' ' ')"
/bin/aurora-app network --wifi forget NexusNet > /dev/null 2>&1
echo "WIFITEST right: $(/bin/aurora-app network --wifi connect NexusNet 'correct horse battery' 2>&1 | tail -1)"
i=0; while ! /bin/aurora-app network --wifi status 2>&1 | grep -q COMPLETED && [ $i -lt 40 ]; do sleep 1; i=$((i + 1)); done
echo "WIFITEST status: $(/bin/aurora-app network --wifi status 2>&1 | tr '\n' ' ')"
echo "WIFITEST READY"
exec /bin/aurora-app network
'''

WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
files = soname_copies(wifi_files())
for program in ('wpa_supplicant', 'wpa_cli'): files['usr/sbin/' + program] = files['usr/lib/nexus-wifitest/' + program]   # where the Network app looks
fat = module('wifi_fatput', ROOT / 'userland/fatput.py'); fs = fat.Fat32(str(DISK), readonly=True)
try:   # the Network app starts wpa_supplicant with a clean environment: the libraries the disk lacks go to the system path
    present = {name for name, *_ in fs.named_entries(fs.lookup_dir(['usr', 'lib', 'x86_64-linux-gnu']))}
finally: fs.f.close()
for path in [p for p in files if p.startswith('usr/lib/nexus-wifitest/') and '.so' in p]:
    base = path.rsplit('/', 1)[1]
    if base not in present: files['usr/lib/x86_64-linux-gnu/' + base] = files[path]
files.update({'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'home/nexus/wifitest.sh': SCRIPT.encode(),
              'usr/libexec/nexus-netd': ROOT_SCRIPT.encode(), 'usr/lib/nexus-wifitest/nexus-netd': OUT / 'nexus-netd.elf',
              'usr/libexec/nexus-polkitd': OUT / 'nexus-polkitd.elf', 'usr/libexec/nexus-auth': OUT / 'nexus-auth.elf',
              'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/wifitest.sh\n'})
files.update(admin.files())
print('staging %d files' % len(files), flush=True)
overlay_stage.stage(DISK, overlay, files)
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay)
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    ap = vm.wait(r'WIFITEST (AP-ENABLED|AP FAILED)', seconds=120, fail=None)
    check('hostapd runs a WPA2-PSK access point on the virtual radio wlan1', ap.group(1) == 'AP-ENABLED', vm.text()[-1500:])
    # Each CLI command has its own process. Its temporary grant ends with that process.
    # The script captures CLI stdout, so use the compositor's window and the broker's decision.
    after = approvals = 0
    deadline = time.monotonic() + 400
    while True:
        event = vm.wait(re.escape(admin.WINDOW) + '|WIFITEST READY', after, deadline - time.monotonic(), fail=None)
        after += event.end()
        if event.group() == 'WIFITEST READY': break
        time.sleep(1.5); vm.type(admin.PASSWORD); vm.tap('ret')
        approved = vm.wait(re.escape(admin.APPROVED), after, 60, fail=None)
        after += approved.end()
        approvals += 1
    log = vm.text()
    check('the broker authorized both connect commands through the password dialog',
          approvals >= 2 and log.count('[64] NETD WIFI-CONNECT uid=1000 ssid=NexusNet -> OK') == 2, approvals)
    scan = re.search(r'WIFITEST scan: ([^\n]*)', log)
    check('the scan lists NexusNet as WPA2', scan and re.match(r'NexusNet\t-?\d+ dBm\tWPA2\t', scan.group(1)), scan and scan.group(0))
    wrong = re.search(r'WIFITEST after-wrong: ([^\n]*)', log)
    check('a wrong passphrase does not connect', wrong and 'iface=wlan0' in wrong.group(1) and 'COMPLETED' not in wrong.group(1), wrong and wrong.group(0))
    right = re.search(r'WIFITEST right: ([^\n]*)', log)
    check('the right one connects through nexus-netd, and connect names the security in use', right and 'security=WPA2 state=COMPLETED' in right.group(1) and '[64] NETD WIFI-CONNECT uid=1000 ssid=NexusNet -> OK' in log,
          (right and right.group(0), re.findall(r'\[64\] NETD WIFI[^\n]*', log)[-3:]))
    status = re.search(r'WIFITEST status: ([^\n]*)', log)
    check('aurora-app network --wifi connect: wlan0 COMPLETED with NexusNet', status and 'COMPLETED' in status.group(1) and 'NexusNet' in status.group(1), status and status.group(0))
    w = vm.wait(r'AURORA WINDOW app=nexus.network title=[^\n]* x=(-?\d+) y=(-?\d+)', after, 60, fail=None)
    buf = re.findall(r'DESKTOP SCALE surface=\d+ app=nexus.network buffer=(\d+)x(\d+)', vm.text())
    page = None
    try: page = vm.wait(r'AURORA WIFI PAGE iface=wlan0 state=COMPLETED ssid=NexusNet networks=(\d+)', after, 30, fail=None)
    except TimeoutError: pass
    check('the Network window\'s Wi-Fi page shows wlan0 connected to NexusNet and the network list', page and int(page.group(1)) >= 1, re.findall(r'AURORA WIFI PAGE[^\n]*', vm.text())[-3:])
    time.sleep(2); shot = vm.shot('wifi')
    if w and buf:
        x, y, bw, bh = int(w.group(1)), int(w.group(2)), int(buf[-1][0]), int(buf[-1][1]); green = 0
        for px in range(max(x, 0), min(x + bw, 1919), 2):
            for py in range(max(y, 0), min(y + bh, 1079), 2):
                r, g, b = shot.getpixel((px, py))
                if abs(r - 0x34) < 45 and abs(g - 0xC7) < 45 and abs(b - 0x59) < 45: green += 1
        check('the screenshot shows the green badge of the connected network (%d pixels)' % green, green >= 20, green)
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
