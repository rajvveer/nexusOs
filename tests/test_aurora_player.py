"""Media Player (arch/x86_64/aurora_player.c): video + sound through Debian's FFmpeg libraries, driven like a user.

python -I tests/test_aurora_player.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only; needs media_install.py --groups player) gets an AC97 sound card recorded to a WAV file. A
script probes the files, then plays clip.avi (MJPEG 320x240 at 10 frames/s: 3 s red, 3 s green, 6 s blue, with a
1 kHz tone), tone.wav (440 Hz, 3 s) and bad.mp4 (garbage) as a playlist:
  the probe names the codecs; the clip opens (mjpeg + pcm, sound card found) and shows red; Space pauses (the position
  stops) and resumes; Right seeks 5 s on (blue); F goes full screen (blue fills the screen), Esc back; Down lowers the
  volume; the clip ends and tone.wav follows (sound only), then bad.mp4 is refused with a reason;
  the recording holds the 1 kHz tone and then the 440 Hz tone; no kernel or user fault.
"""
from pathlib import Path
import math
import re
import struct
import sys
import time
import wave

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import aurora_fixtures as fx  # noqa: E402
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else desk_vm.nexus_paths.runs('player')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(desk_vm.nexus_paths.desk_source())
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


def count_color(shot, box, rgb, tolerance=50):
    x0, y0, x1, y1 = box; n = 0
    for y in range(max(0, y0), min(shot.height, y1), 6):
        for x in range(max(0, x0), min(shot.width, x1), 6):
            p = shot.getpixel((x, y))
            if all(abs(p[i] - rgb[i]) <= tolerance for i in range(3)): n += 1
    return n


def goertzel(samples, hz, rate=48000):
    k = 2 * math.cos(2 * math.pi * hz / rate); s1 = s2 = 0.0
    for x in samples: s0 = x + k * s1 - s2; s2 = s1; s1 = s0
    return 2 * math.sqrt(max(s1 * s1 + s2 * s2 - k * s1 * s2, 0)) / len(samples)


def tones(path):
    with wave.open(str(path), 'rb') as w:
        rate, channels, n = w.getframerate(), w.getnchannels(), w.getnframes(); data = w.readframes(n)
    left = struct.unpack('<%dh' % (len(data) // 2), data)[::channels]; out = []
    for i in range(0, len(left) - 4800, 4800):
        chunk = left[i:i + 4800]
        if max(abs(v) for v in chunk[::16]) < 300: out.append('-'); continue
        a, b = goertzel(chunk, 440, rate), goertzel(chunk, 1000, rate)
        out.append('k' if b > 1000 and b > 4 * a else 'a' if a > 1000 and a > 4 * b else '?')
    return ''.join(out)


SCRIPT = r'''#!/bin/sh
export AURORA_UI_TRACE=1; A=/bin/aurora-app; M=/home/nexus/media
$A player --probe $M/clip.avi
$A player --probe $M/bad.mp4
$A player $M/clip.avi $M/tone.wav $M/bad.mp4
echo "[64] PLTEST DONE"
'''
RED, GREEN, BLUE = (230, 20, 20), (20, 200, 20), (20, 20, 230)
WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
capture = WORK / 'player.wav'; capture.unlink(missing_ok=True)
files = {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf',
         'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/media/test.sh\n', 'home/nexus/media/test.sh': SCRIPT.encode(),
         'home/nexus/media/clip.avi': fx.avi([(3, RED), (3, GREEN), (6, BLUE)]), 'home/nexus/media/tone.wav': fx.wav(3, 440),
         'home/nexus/media/bad.mp4': b'\x00\x00\x00\x18ftypisom' + bytes(range(256)) * 40}
overlay_stage.stage(DISK, overlay, files)
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay,
                    extra=('-audiodev', f'wav,id=snd0,path={capture},out.frequency=48000', '-device', 'AC97,audiodev=snd0'))
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    o = vm.wait(r'AURORA PLAYER OPEN path=/home/nexus/media/clip.avi duration=([\d.]+) video=(\d+)x(\d+)@([\d.]+) vcodec=(\S+) audio=yes acodec=(\S+) sound=(\d)', seconds=90, fail=None)
    log = vm.text()
    pr = re.search(r'AURORA PLAYER PROBE ok=1 path=/home/nexus/media/clip.avi format=(\S+) duration=([\d.]+) video=(\S+) (\d+)x(\d+) audio=(\S+) (\d+)Hz', log)
    bad = re.search(r'AURORA PLAYER PROBE ok=0 path=/home/nexus/media/bad.mp4 why=([^\n]+)', log)
    check('--probe: avi with mjpeg 320x240 + pcm 48 kHz; garbage refused', pr and pr.group(3) == 'mjpeg' and pr.group(4) == '320' and pr.group(7) == '48000' and bad, (pr and pr.group(0), bad and bad.group(0)))
    check('the clip opens: 12 s, 320x240 at 10 fps, mjpeg + pcm, sound card found', o and abs(float(o.group(1)) - 12) < 0.6 and o.group(2) == '320' and o.group(5) == 'mjpeg' and o.group(6).startswith('pcm') and o.group(7) == '1', o and o.group(0))
    w = vm.wait(r'AURORA WINDOW app=nexus.player title=[^\n]* x=(-?\d+) y=(-?\d+)', seconds=30, fail=None)
    wx, wy = (int(w.group(1)), int(w.group(2))) if w else (520, 220)
    box = (wx, wy + 60, wx + 880, wy + 480)   # above the controls
    time.sleep(1.2); shot = vm.shot('red')
    p1 = seen(vm, r'AURORA PLAYER POSITION t=([\d.]+) frames=([1-9]\d*)', 0, 10)
    check('playing: the picture is red and frames are shown', count_color(shot, box, RED) > 500 and p1 and int(p1.group(2)) > 0, (count_color(shot, box, RED), p1 and p1.group(0)))
    mark = len(vm.text()); vm.tap('spc'); pa = seen(vm, r'AURORA PLAYER PAUSED at=([\d.]+)', mark, 10)
    time.sleep(2.5); moved = seen(vm, r'AURORA PLAYER POSITION', len(vm.text()) - 0, 1)
    mark2 = len(vm.text()); time.sleep(2); after = re.findall(r'AURORA PLAYER POSITION t=([\d.]+)', vm.text()[mark2:])
    vm.tap('spc'); re_ = seen(vm, r'AURORA PLAYER RESUMED at=([\d.]+)', mark, 10)
    check('Space pauses (the position stops) and resumes', pa and re_ and not after and abs(float(re_.group(1)) - float(pa.group(1))) < 0.3, (pa and pa.group(0), after, re_ and re_.group(0)))
    time.sleep(.5); mark = len(vm.text()); vm.tap('right'); sk = seen(vm, r'AURORA PLAYER SEEK to=([\d.]+)', mark, 10); time.sleep(1.5)
    shot = vm.shot('blue')
    check('Right seeks 5 s on: blue', sk and 6 < float(sk.group(1)) < 10 and count_color(shot, box, BLUE) > 500, (sk and sk.group(0), count_color(shot, box, BLUE)))
    mark = len(vm.text()); vm.tap('f'); fs = seen(vm, r'AURORA PLAYER FULLSCREEN on', mark, 10); time.sleep(1.5)
    shot = vm.shot('fullscreen'); full = count_color(shot, (0, 0, 1920, 1080), BLUE)
    vm.tap('esc'); fo = seen(vm, r'AURORA PLAYER FULLSCREEN off', mark, 10)
    check('F: full screen (blue fills the screen), Esc leaves it', fs and fo and full > 20000, (bool(fs), bool(fo), full))
    mark = len(vm.text()); vm.tap('down'); vm.tap('down'); vol = seen(vm, r'AURORA PLAYER VOLUME percent=60', mark, 10)
    check('Down lowers the volume (80 -> 60 %)', vol, vol and vol.group(0))
    e1 = vm.wait(r'AURORA PLAYER ENDED index=1 frames=(\d+)', seconds=40, fail=None)
    t2 = vm.wait(r'AURORA PLAYER OPEN path=/home/nexus/media/tone.wav duration=([\d.]+) video=0x0@[\d.]+ vcodec=- audio=yes acodec=(\S+) sound=1', seconds=20, fail=None)
    e2 = vm.wait(r'AURORA PLAYER ENDED index=2', seconds=30, fail=None)
    b3 = vm.wait(r'AURORA PLAYER ERROR path=/home/nexus/media/bad.mp4 why=([^\n]+)', seconds=30, fail=None)
    check('the playlist goes on: the clip ends, tone.wav plays (sound only), bad.mp4 is refused', e1 and int(e1.group(1)) > 20 and t2 and abs(float(t2.group(1)) - 3) < 0.3 and e2 and b3,
          (e1 and e1.group(0), t2 and t2.group(0), bool(e2), b3 and b3.group(0)))
    time.sleep(2); vm.key('ctrl', True); vm.tap('w'); vm.key('ctrl', False); done = seen(vm, r'PLTEST DONE', 0, 30)
    log = vm.text()
    check('no kernel or user fault', done and 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
try:
    pattern = tones(capture); compact = re.sub(r'(.)\1+', r'\1', pattern.replace('?', '').replace('-', ''))
    check('the recording: the clip\'s 1 kHz tone, then the 440 Hz tone', 'ka' in compact and pattern.count('k') >= 20 and pattern.count('a') >= 15, pattern)
finally:
    capture.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
