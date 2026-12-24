"""Per-application volume: the kernel mixer's per-substream volume (sound.c: PCM-interface "PCM Playback Volume" index = substream,
/proc/asound/cardN/pcm0p/subM/status, ALSA control events) and Aurora's per-application volumes (aurora_appvolume.c:
set-app-volume, remembered per program, applied on the next open), heard in QEMU's WAV capture of an AC'97 card.

python -I tests/test_aurora_appvolume.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N[,M]]

The desktop disk (read only; a qcow2 overlay holds this tree's desktop.elf, aurora-app and /bin/appvoltest[-a|-b] =
arch/x86_64/appvol_user.c with Debian's alsa-lib) boots with "/bin/appvoltest suite" as the desktop's application:
/bin/appvoltest-a plays 440 Hz and /bin/appvoltest-b 1000 Hz at the same time; after 2.5 s Aurora turns A down to
25 % (set-app-volume, as Settings > Sound does), after 5 s B is muted through ALSA (snd_ctl_elem_write); hostile writes
(out of range, an inactive element, reading events without subscribing) fail as on Linux; a second run of A gets the
remembered 25 % from Aurora. The WAV is cut into 100 ms windows and each tone's amplitude measured (Goertzel): both
full, then A at ~25 % with B full, then A at ~25 % with B silent, in that order (>= 1 s each).
"""
from pathlib import Path
import math
import re
import struct
import sys
import wave

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import nexus_paths  # noqa: E402
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else nexus_paths.runs('appvolume')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else nexus_paths.test_disk()   # a writable copy: staged in place
SMPS = [int(x) for x in (argv[argv.index('--smp') + 1] if '--smp' in argv else '2').split(',')]
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:400]), flush=True)


def goertzel(samples, hz, rate=48000):
    k = 2 * math.cos(2 * math.pi * hz / rate); s1 = s2 = 0.0
    for x in samples: s0 = x + k * s1 - s2; s2 = s1; s1 = s0
    power = s1 * s1 + s2 * s2 - k * s1 * s2
    return 2 * math.sqrt(max(power, 0)) / len(samples)


def analyse(path):
    with wave.open(str(path), 'rb') as w:
        rate, channels, width, n = w.getframerate(), w.getnchannels(), w.getsampwidth(), w.getnframes(); data = w.readframes(n)
    assert width == 2 and rate == 48000, (width, rate)
    left = struct.unpack('<%dh' % (len(data) // 2), data)[::channels]
    windows = []
    for i in range(0, len(left) - 4800, 4800):
        chunk = left[i:i + 4800]
        if max(abs(v) for v in chunk[::16]) < 200: windows.append((0.0, 0.0)); continue
        windows.append((goertzel(chunk, 440), goertzel(chunk, 1000)))
    return windows


def classify(a, b):
    def near(v, want): return abs(v - want) <= want * 0.3
    if near(a, 8000) and near(b, 8000): return 'both'
    if near(a, 2000) and near(b, 8000): return 'a-low'
    if near(a, 2000) and b < 400: return 'a-low-b-mute'
    return '-'


for smp in SMPS:
    work = WORK / ('smp%d' % smp); work.mkdir(parents=True, exist_ok=True)
    stage_dir = work / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
    capture = work / 'audio.wav'; capture.unlink(missing_ok=True)
    overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'bin/appvoltest': OUT / 'appvol_user.elf',
                                        'bin/appvoltest-a': OUT / 'appvol_user.elf', 'bin/appvoltest-b': OUT / 'appvol_user.elf',
                                        'nexus/desktop.args': b'--aurora\n/bin/appvoltest\nsuite\n'})
    vm = desk_vm.DeskVm(work, DISK, heads=1, accel=ACCEL, smp=smp, usb=True, vnc_heads=[], overlay=overlay,
                        extra=('-audiodev', f'wav,id=snd0,path={capture},out.frequency=48000', '-device', 'AC97,audiodev=snd0'))
    try:
        vm.wait(r'\[64\] AURORA READY', seconds=300)
        result = vm.wait(r'\[64\] APPVOL RESULT (PASS|FAIL)[^\n]*', seconds=240, fail=None)
        log = vm.text()
        for state, name in re.findall(r'\[64\] APPVOL (PASS|FAIL) ([^\n]*)', log): check('smp%d: %s' % (smp, name.strip()), state == 'PASS', name)
        check('smp%d: Aurora applied the remembered volume (log)' % smp, re.search(r'AURORA APP VOLUME applied app=appvoltest-a pid=\d+ card=0 sub=\d+ percent=25', log),
              re.findall(r'AURORA APP VOLUME[^\n]*', log))
        check('smp%d: no kernel or user fault' % smp, 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
    finally:
        vm.close(); overlay.unlink(missing_ok=True)
    if capture.exists():
        windows = analyse(capture); states = [classify(a, b) for a, b in windows]
        runs = []
        for s in states:
            if runs and runs[-1][0] == s: runs[-1][1] += 1
            else: runs.append([s, 1])
        long = [s for s, n in runs if s != '-' and n >= 10]
        order = [s for i, s in enumerate(long) if not i or long[i - 1] != s]
        print('INFO smp%d windows: %s' % (smp, ' '.join('%s*%d' % (s, n) for s, n in runs if n >= 3)), flush=True)
        check('smp%d: heard both, then A at 25 %% with B full, then B muted (WAV)' % smp, order[:3] == ['both', 'a-low', 'a-low-b-mute'], order)
        capture.unlink(missing_ok=True)
    else: check('smp%d: WAV captured' % smp, False, 'no audio.wav')
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
