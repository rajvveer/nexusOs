"""Boot Android (Waydroid's LineageOS 20 x86_64 image) in a container on native NexusOS, headless.

    python -I tests/test_x64_android.py [WORK] [--base IMAGE] [--seconds 600]
           [--tcg] [--smp 4] [--mem 4096] [--display] [--shots 60,120,170] [--input 200:click:712:1013,...]

BASE is built once by tests/android_image.py (NexusOS ext4 root + /android); its default is the NEXUS_ANDROID_IMAGE
setting (arch/x86_64/nexus_paths.py). Before each run the current
/bin/android64 (arch/x86_64/android_user.c), the /nexus/test-android marker and /nexus/android.conf are written into
BASE; the VM then boots a qcow2 overlay in WORK (deleted afterwards), so every run starts from the same disk. The
kernel runs /bin/android64 as root (kernel.c test-android), which does LXC's part and starts /init in the container
(see android_user.c). The serial log is WORK/android.log; "[and]" lines come from the launcher and the container.

Milestone checks (Android phase 2): init stays alive, servicemanager and logd run, logcat returns records.

--display runs the launcher under the Aurora compositor (desktop.elf as /bin/desktop64, its libraries and xkb data
staged once into BASE) on QEMU's standard VGA; the launcher hands Aurora's Wayland socket to Waydroid's hwcomposer.
QMP screendumps at the --shots times (seconds after QEMU starts) go to WORK/shot-<s>.png. --input sends QMP input at
given times through a USB tablet and keyboard (screen pixels of the 1920x1080 display): T:click:X:Y, T:drag:X1:Y1:X2:Y2,
T:key:QCODE (e.g. 230:key:esc), T:combo:ctrl+spc (keys held together), T:type:clock (letters, digits, spaces as _).

--desktop runs Aurora's desktop instead (desktop64 --aurora as the desktop user, uid 1000): Aurora starts
android-session (this launcher, set-user-ID root at /android/nexus/bin/android-session, the Android disk's place)
at login, which runs Android when an app is opened from Spotlight or Launchpad, as on a desktop disk. The run
ends after the last --shots/--input step (Aurora keeps running); the checks follow android-session's log lines.
"""
from pathlib import Path
import argparse, hashlib, importlib.util, json, re, socket, subprocess, sys, time
sys.path.insert(0, str(Path(__file__).resolve().parent)); import nexus_paths  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
QEMU_IMG = r'C:\Program Files\qemu\qemu-img.exe'
spec = importlib.util.spec_from_file_location('ext4lib', ROOT / 'userland/ext4lib.py')
ext4lib = importlib.util.module_from_spec(spec); spec.loader.exec_module(ext4lib)

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument('work', nargs='?', type=Path, default=nexus_paths.runs('native64-android'))
ap.add_argument('--base', type=Path, default=nexus_paths.file('NEXUS_ANDROID_IMAGE', nexus_paths.data() / 'disks/android-root.img'))
ap.add_argument('--seconds', type=int, default=600)
ap.add_argument('--tcg', action='store_true'); ap.add_argument('--smp', type=int, default=4); ap.add_argument('--mem', type=int, default=4096)
ap.add_argument('--keep', action='store_true', help='keep the overlay (the container disk after the run)')
ap.add_argument('--display', action='store_true', help='run under Aurora with a VGA display (Waydroid hwcomposer -> Wayland)')
ap.add_argument('--trace', action='store_true', help='with --display: Aurora logs the Wayland protocol (WAYLAND_DEBUG=server)')
ap.add_argument('--shots', default='60,120,170', help='--display: screendump times in seconds after QEMU starts')
ap.add_argument('--input', default='', help='--display: T:click:X:Y, T:drag:X1:Y1:X2:Y2 or T:key:QCODE, comma-separated')
ap.add_argument('--qmp-port', type=int, default=47613)
ap.add_argument('--multi-window', action='store_true', help='Waydroid multi-window mode: one window per Android task (Aurora integration)')
ap.add_argument('--actions', default='', help='launcher actions, comma-separated T:VERB[:ARG[:ARG]] (launch:PKG, fullui, apps, setprop:K:V)')
ap.add_argument('--audio', action='store_true', help="a sound card recorded by QEMU's wav backend (WORK/audio.wav): Android's sound must reach it (use with --actions T:tone or T:notify)")
ap.add_argument('--audio-card', choices=['ac97', 'hda', 'hda-timer'], default='ac97',
                help="ac97: the desktop launcher's default; hda: its NEXUS_AUDIO=hda (use-timer=false); hda-timer: QEMU's default HDA "
                     "timer mode, which drops audio on Windows hosts (build.py desktop_audio_options)")
ap.add_argument('--network', action='store_true', help="also require Android's network to be VALIDATED (internet through QEMU's user network)")
ap.add_argument('--desktop', action='store_true', help="Aurora's desktop (uid 1000) starting android-session itself (implies --display and --multi-window)")
a = ap.parse_args()
if a.desktop: a.display = a.multi_window = True
WORK = a.work; WORK.mkdir(parents=True, exist_ok=True)
nexus_paths.refuse_user_disk(a.base, 'Android base image')   # patch() below writes BASE
assert a.base.exists(), f'{a.base} missing: build it with tests/android_image.py'

spec = importlib.util.spec_from_file_location('android_image', ROOT / 'tests/android_image.py')
android_image = importlib.util.module_from_spec(spec); spec.loader.exec_module(android_image)
fs = ext4lib.Writer(str(a.base))
android_image.patch(fs, multi_window=a.multi_window)
fs.put_bytes((OUT / 'android_user.elf').read_bytes(), 'bin/android64', 0o755, 0, 0)
fs.put_bytes(b'1', 'nexus/test-android', 0o644, 0, 0)


def tone_dex():
    """tests/android_tone/Tone.java as a dex (javac + the Android SDK's d8), or None without a JDK and an SDK."""
    import os, shutil, subprocess
    sdk = next((Path(p) for p in (os.environ.get('ANDROID_HOME'), os.environ.get('ANDROID_SDK_ROOT'),
                                  os.path.join(os.environ.get('LOCALAPPDATA', ''), 'Android', 'Sdk')) if p and Path(p).is_dir()), None)
    jdk = next((Path(p) for p in (os.environ.get('JAVA_HOME'), r'C:\Program Files\Android\Android Studio\jbr') if p and (Path(p) / 'bin').is_dir()), None)
    if not sdk or not jdk: return None
    jars = sorted((sdk / 'platforms').glob('android-3[3-9]*/android.jar')); d8 = sorted((sdk / 'build-tools').glob('*/d8.bat'))
    if not jars or not d8: return None
    out = WORK / 'tone'; shutil.rmtree(out, ignore_errors=True); (out / 'classes').mkdir(parents=True)
    env = dict(os.environ, JAVA_HOME=str(jdk))
    subprocess.run([str(jdk / 'bin/javac'), '-source', '11', '-target', '11', '-nowarn', '-cp', str(jars[0]), '-d', str(out / 'classes'),
                    str(ROOT / 'tests/android_tone/Tone.java')], check=True, capture_output=True)
    subprocess.run(['cmd', '/c', str(d8[-1]), '--min-api', '33', '--lib', str(jars[0]), '--output', str(out), str(out / 'classes/Tone.class')],
                   check=True, capture_output=True, env=env)
    return (out / 'classes.dex').read_bytes()


def alsa_probe():
    """tests/android_alsa/alsaprobe.c built with the Android NDK (Android's alsa-lib errors, the "alsa" action), or None."""
    import os, subprocess
    sdk = Path(os.environ.get('ANDROID_HOME') or os.path.join(os.environ.get('LOCALAPPDATA', ''), 'Android', 'Sdk'))
    clang = sorted(sdk.glob('ndk/*/toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe'))
    if not clang: return None
    out = WORK / 'alsaprobe'
    subprocess.run([str(clang[-1]), '--target=x86_64-linux-android33', '-O2', '-o', str(out), str(ROOT / 'tests/android_alsa/alsaprobe.c')], check=True, capture_output=True)
    return out.read_bytes()

if a.audio:   # the tone action: AudioTrack in Android (as the shell user) -> ... -> the HD Audio card QEMU records
    dex = tone_dex()
    if dex: fs.put_bytes(dex, 'android/data/nexus/tone.dex', 0o644, 0, 0)
    print('[android] tone.dex', f'{len(dex)} bytes' if dex else 'not built (no JDK or Android SDK): the tone action fails')
    probe = alsa_probe()
    if probe: fs.put_bytes(probe, 'android/vendor/bin/alsaprobe', 0o755, 0, 2000)
for script in sorted((ROOT / 'tests/android_scripts').glob('*.sh')):   # the "sh" action's scripts (diagnostics)
    fs.put_bytes(script.read_bytes().replace(b'\r\n', b'\n'), 'android/data/nexus/' + script.name, 0o755, 0, 0)
conf = f'/android {a.seconds}\n' + ''.join(f'at {" ".join(x.split(":"))}\n' for x in a.actions.split(',') if x)
fs.put_bytes(conf.encode(), 'nexus/android.conf', 0o644, 0, 0)


def remove(path):
    parts = fs.split(path); parent = fs.lookup('/'.join(parts[:-1])) if len(parts) > 1 else 2
    entry = parent is not None and next((e for e in fs.dir_entries(parent) if e[0] == parts[-1].encode()), None)
    if entry: fs.remove_entry(parent, entry[0]); fs.unlink_inode(entry[1])


def stage_display():
    """Aurora (desktop.elf) + libwayland-server, libffi, libxkbcommon, libpng (app icons) and the xkb data, once per
    desktop.elf."""
    runtime = OUT / 'chrome-root/usr'
    desktop = (OUT / 'desktop.elf').read_bytes()
    stamp = (hashlib.sha256(desktop).hexdigest() + '+png').encode()
    ino = fs.lookup('nexus/android-display-staged')
    if ino is not None and bytes(fs.read_file(fs.read_inode(ino))) == stamp: return
    fs.put_bytes(desktop, 'bin/desktop64', 0o755, 0, 0)
    for source, name in (('libwayland-server.so.0.23.1', 'libwayland-server.so.0'), ('libffi.so.8.1.4', 'libffi.so.8'),
                         ('libxkbcommon.so.0.0.0', 'libxkbcommon.so.0'), ('libpng16.so.16.48.0', 'libpng16.so.16')):
        fs.put_bytes((runtime / 'lib/x86_64-linux-gnu' / source).read_bytes(), 'lib/x86_64-linux-gnu/' + name, 0o755, 0, 0)
    if fs.lookup('lib/x86_64-linux-gnu/libz.so.1') is None:
        fs.put_bytes((runtime / 'lib/x86_64-linux-gnu/libz.so.1.3.1').read_bytes(), 'lib/x86_64-linux-gnu/libz.so.1', 0o755, 0, 0)
    xkb = runtime / 'share/X11/xkb'; count = 0
    for path in sorted(xkb.rglob('*')):
        guest = 'usr/share/X11/xkb/' + path.relative_to(xkb).as_posix()
        if path.is_symlink(): remove(guest); fs.symlink(str(Path(path.readlink()).as_posix()).encode(), guest)
        elif path.is_dir(): fs.ensure_dir(fs.split(guest))
        else: fs.put_bytes(path.read_bytes(), guest, 0o644, 0, 0); count += 1
    fs.ensure_dir(['run', 'user', '1000'])
    fs.put_bytes(stamp, 'nexus/android-display-staged', 0o644, 0, 0)
    print(f'[display] staged desktop64, 4 libraries and {count} xkb files', flush=True)


if a.display:
    stage_display(); fs.put_bytes(b'desktop' if a.desktop else b'trace' if a.trace else b'1', 'nexus/android-display', 0o644, 0, 0)
else:
    remove('nexus/android-display')
if a.desktop:   # the Android disk's layout: the helper set-user-ID root, for the desktop user's group only
    disk_tool = importlib.util.spec_from_file_location('android_disk', ROOT / 'arch/x86_64/android_disk.py')
    android_disk = importlib.util.module_from_spec(disk_tool); disk_tool.loader.exec_module(android_disk)
    fs.put_bytes(android_disk.session_bytes(), 'android/nexus/bin/android-session', 0o4750, 0, 1000)   # the static build
    fs.put_bytes(android_disk.android_icon(), 'android/nexus/android.png', 0o644, 0, 0)
    fs.ensure_dir(['home']); fs.ensure_dir(['home', 'nexus'], 0o755, 1000, 1000); fs.setattr('home/nexus', 0o755, 1000, 1000)
    fs.ensure_dir(['run', 'user', '1000']); fs.setattr('run/user/1000', 0o700, 1000, 1000)
else:
    remove('android/nexus/bin/android-session'); remove('android/nexus/android.png')
fs.close()

overlay = WORK / 'android-overlay.qcow2'; overlay.unlink(missing_ok=True)
subprocess.run([QEMU_IMG, 'create', '-q', '-f', 'qcow2', '-b', str(a.base), '-F', 'raw', str(overlay)], check=True)
serial = WORK / 'android.log'; serial.unlink(missing_ok=True)
CPU = 'qemu64,+rdrand,+ssse3,+sse4.1,+sse4.2,+popcnt,+aes,+pclmulqdq,+xsave,+avx,+avx2,+fma,+f16c,+bmi1,+bmi2,+movbe,+abm,+smep,+smap'   # as tests/aurora_vm.py
accel = ['-accel', 'tcg'] if a.tcg else ['-accel', 'whpx,kernel-irqchip=off']
cmd = [QEMU, *accel, '-cpu', 'max' if a.tcg else CPU, '-smp', str(a.smp), '-m', str(a.mem), '-machine', 'q35',
       '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on', '-boot', 'a',
       '-drive', f'if=none,id=root,file={overlay},format=qcow2', '-device', 'nvme,serial=root,drive=root',
       '-display', 'none', '-vga', 'none', '-serial', f'file:{serial}', '-no-reboot',
       '-device', 'isa-debug-exit,iobase=0xf4,iosize=4',
       *(['-audiodev', f'wav,id=snd0,path={WORK / "audio.wav"},out.frequency=48000,timer-period=5000,out.buffer-length=40000',
          *{'ac97': ['-device', 'AC97,audiodev=snd0'], 'hda': ['-device', 'ich9-intel-hda', '-device', 'hda-duplex,audiodev=snd0,use-timer=false'],
            'hda-timer': ['-device', 'ich9-intel-hda', '-device', 'hda-duplex,audiodev=snd0']}[a.audio_card]] if a.audio else []),
       *(['-device', 'VGA,id=video0', '-device', 'qemu-xhci,id=xhci', '-device', 'usb-kbd,bus=xhci.0,display=video0',
          '-device', 'usb-tablet,bus=xhci.0,display=video0', '-qmp', f'tcp:127.0.0.1:{a.qmp_port},server,nowait']
         if a.display else [])]
t0 = time.time()
proc = subprocess.Popen(cmd, stdout=(WORK / 'qemu.log').open('wb'), stderr=subprocess.STDOUT)
# As the desktop launcher does: Windows power throttling of a window-less QEMU stalls the guest (dropouts, slow timers).
spec = importlib.util.spec_from_file_location('nexus_build', ROOT / 'arch/x86_64/build.py')
nexus_build = importlib.util.module_from_spec(spec); spec.loader.exec_module(nexus_build); nexus_build.unthrottle(proc.pid)
print(f'VM pid {proc.pid}, {"TCG" if a.tcg else "WHPX"}, smp {a.smp}, {a.mem} MiB, container {a.seconds} s', flush=True)


def screenshots():
    """QMP screendumps at the --shots times, converted to PNG (PIL), and the --input actions, in time order."""
    from PIL import Image
    steps = sorted([(int(x), 'shot', []) for x in a.shots.split(',') if x.strip()] +
                   [(int(x.split(':')[0]), x.split(':')[1], x.split(':')[2:]) for x in a.input.split(',') if x.strip()],
                   key=lambda step: (step[0], step[1] == 'shot'))
    try:
        s = socket.create_connection(('127.0.0.1', a.qmp_port), timeout=30); f = s.makefile('rwb')
        def command(name, arguments=None):
            f.write(json.dumps({'execute': name, **({'arguments': arguments} if arguments else {})}).encode() + b'\n'); f.flush()
            while True:
                reply = json.loads(f.readline())
                if 'event' not in reply: return reply
        f.readline(); command('qmp_capabilities')
        def point(x, y):
            command('input-send-event', {'device': 'video0', 'events': [
                {'type': 'abs', 'data': {'axis': 'x', 'value': int(int(x) * 32767 / 1919)}},
                {'type': 'abs', 'data': {'axis': 'y', 'value': int(int(y) * 32767 / 1079)}}]}); time.sleep(.15)
        def button(down):
            command('input-send-event', {'device': 'video0', 'events': [{'type': 'btn', 'data': {'button': 'left', 'down': down}}]}); time.sleep(.15)
        for t, kind, args in steps:
            while time.time() - t0 < t:
                if proc.poll() is not None: return
                time.sleep(1)
            if kind == 'click': point(*args); button(True); button(False)
            elif kind == 'drag':
                point(*args[:2]); button(True)
                for i in range(1, 11): point(int(args[0]) + (int(args[2]) - int(args[0])) * i // 10, int(args[1]) + (int(args[3]) - int(args[1])) * i // 10)
                button(False)
            elif kind == 'key':
                for down in (True, False):
                    command('input-send-event', {'events': [{'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': args[0]}}}]}); time.sleep(.1)
            elif kind == 'combo':   # ctrl+spc: pressed in order, released in reverse
                keys = args[0].split('+')
                for down, order in ((True, keys), (False, keys[::-1])):
                    for k in order: command('input-send-event', {'events': [{'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': k}}}]}); time.sleep(.08)
            elif kind == 'type':
                for ch in args[0]:
                    code = 'spc' if ch == '_' else ch.lower()
                    for down in (True, False):
                        command('input-send-event', {'events': [{'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': code}}}]}); time.sleep(.06)
            if kind != 'shot': print(f'[display] {t} s: {kind} {" ".join(args)}', flush=True); continue
            ppm = WORK / f'shot-{t}.ppm'; ppm.unlink(missing_ok=True)
            reply = command('screendump', {'filename': str(ppm).replace('\\', '/')})
            if ppm.exists():
                Image.open(ppm).save(WORK / f'shot-{t}.png'); ppm.unlink()
                print(f'[display] shot-{t}.png', flush=True)
            else: print(f'[display] screendump at {t} s failed: {reply}', flush=True)
    except (OSError, ValueError) as error:
        print(f'[display] QMP: {error}', flush=True)


try:
    if a.display:
        time.sleep(2); screenshots()
    if a.desktop:   # Aurora keeps running: the test ends with its last step
        time.sleep(3); proc.kill(); proc.wait(); code = 'ended'
    else: code = proc.wait(a.seconds + 600)
except subprocess.TimeoutExpired:
    proc.kill(); proc.wait(); code = 'timeout'
elapsed = time.time() - t0
text = serial.read_text('latin1') if serial.exists() else ''
if not a.keep: overlay.unlink(missing_ok=True)

lines = text.splitlines()
fatal = [l for l in lines if 'KERNEL_FAULT' in l or 'uncontained kernel exception' in l or 'PANIC' in l.upper() and '[64]' in l]
print(f'QEMU exit {code} after {elapsed:.0f} s; {len(lines)} serial lines, {sum(1 for l in lines if l.startswith("[and]"))} container lines')
for l in lines:
    if l.startswith('[and] SUMMARY') or l.startswith('[and] PS ') or 'FAIL' in l and l.startswith('[and]'): print(' ', l[:300])
summary = next((l for l in lines if l.startswith('[and] SUMMARY')), '')
if a.desktop:
    for l in lines:
        if re.search(r'android-session daemon|BOOTED|APPS |LAUNCH |FULLUI|INSTALL|AURORA (ANDROID|LAUNCH|WINDOW app=waydroid|NOTIFY app=Android|WINEAPPS ICON|TILE|SNAP)|FAIL', l): print(' ', l[:300])
    checks = {
        'Aurora started android-session': '[64] AURORA ANDROID SESSION pid=' in text,
        'android-session daemon up': 'android-session daemon: root' in text,
        'no kernel fault': not fatal,
        'Android booted': bool(re.search(r'\[and\] BOOTED in', text)),
        'apps listed': bool(re.search(r'\[and\] APPS \d+ listed \((\d+) launchable\)', text)),
        'app launched from Spotlight': '[64] AURORA LAUNCH app=android:' in text,
        'Android app window': '[64] AURORA ANDROID WINDOW app=waydroid.' in text,
        'Android app icons': bool(re.search(r'AURORA WINEAPPS ICON app=.* file=/android/data/icons/', text)),
    }
    for name, ok in checks.items(): print(('PASS ' if ok else 'FAIL ') + name)
    for l in fatal[:5]: print('  ', l[:300])
    sys.exit(0 if all(checks.values()) else 1)
checks = {
    'launcher ran': '[64] ANDROID RUN DONE' in text,
    'no kernel fault': not fatal,
    'init alive': 'init=alive' in summary,
    'servicemanager': 'servicemanager=1' in summary,
    'logd': 'logd=1' in summary,
    'logcat records': bool(re.search(r'\[and\] logcat: (\d+) lines', text)) and int(re.search(r'\[and\] logcat: (\d+) lines', text).group(1)) > 0,
}
# the network shadow (netlink.c): Android's netd/IpClient configure eth0 without taking NexusOS's own address or route
host_before = re.search(r'host network before Android: eth0 ([\d.]+|none)', text)
host_after = re.search(r'host network with Android running: eth0 ([\d.]+|none), default route (\w+)', text)
checks['NexusOS network kept'] = bool(host_after) and host_after.group(1) != 'none' and host_after.group(2) == 'yes' and \
    (not host_before or host_before.group(1) in ('none', host_after.group(1)))
validated = re.search(r'connectivity\| .*Transports: ETHERNET.*VALIDATED', text)
if a.network: checks['Android network VALIDATED (internet)'] = bool(validated)
if a.display:   # shared storage: vold mounts /mnt/user/0/emulated through /dev/fuse (fuse.c), MediaProvider serves it
    fuse = re.search(r'storage\| \S+ /mnt/user/0/emulated fuse ', text)
    folders = re.findall(r'\[and\] storage\| (Alarms|DCIM|Documents|Download|Movies|Music|Pictures)\s*$', text, re.M)
    print(f'  storage: FUSE mount {"yes" if fuse else "no"}, folders {sorted(set(folders))}')
    checks['Android shared storage (/storage/emulated through FUSE)'] = bool(fuse) and 'Download' in folders
if a.audio:   # the wav backend records what the guest's DMA played (S16LE stereo after the 44-byte header)
    import array
    raw = (WORK / 'audio.wav').read_bytes()[44:] if (WORK / 'audio.wav').exists() else b''
    pcm = array.array('h', raw[:len(raw) // 2 * 2]); peak = max((abs(v) for v in pcm), default=0)
    loud = sum(1 for v in pcm if abs(v) > 500)
    rate = int.from_bytes((WORK / 'audio.wav').read_bytes()[24:28], 'little') if raw else 0
    print(f'  audio: {len(pcm) / 2 / max(rate, 1):.1f} s recorded at {rate} Hz, peak {peak}, {loud} samples above 500')
    checks['Android sound reached the speaker'] = peak > 1000 and loud > 4800
# boot cost of netd's firewall setup (android_iptables.c answers its batches; the real iptables-restore failed and restarted)
chains = re.search(r'netd\s*\(\s*\d+\): Creating child chains: (\d+)us', text)
restarts = len(re.findall(r'D/Netd\s*\(\s*\d+\): ip6?tables-restore process \d+ terminated', text))
boot = re.search(r'SurfaceFlinger\(\s*\d+\): Boot is finished \((\d+) ms\)', text)
print(f'  netd child chains {int(chains.group(1)) / 1e6:.2f} s, iptables-restore restarts {restarts}' if chains else '  netd child chains: not logged',
      f', Android boot {int(boot.group(1)) / 1000:.1f} s' if boot else '')
if chains: checks['netd firewall setup without restarts'] = restarts == 0
for l in re.findall(r'\[and\] (?:host network .*|connectivity\| .*Transports:.*|ACTION tz .*)', text)[:8]: print('  ' + l[:240])
for name, ok in checks.items(): print(('PASS ' if ok else 'FAIL ') + name)
for l in fatal[:5]: print('  ', l[:300])
sys.exit(0 if all(checks.values()) else 1)
