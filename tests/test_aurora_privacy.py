"""Privacy & Security: microphone permission per application (kernel capture volume, sound.c; Aurora's policy,
aurora_appvolume.c; System Settings, aurora_settings_privacy.c), driven like a user.

python -I tests/test_aurora_privacy.py [WORK] [--disk DESKTOP64.img] [--tcg] [--smp N]

The desktop disk (read only) boots with an HDA codec that can record (hda-duplex) and the kernel option
snd.test-capture=tone (every recording gets a 1 kHz tone instead of the silent QEMU input). A script runs /bin/appvoltest
record (Debian's alsa-lib) three times:
  1. allowed: the recording holds the tone, Aurora reports the recorder ("microphone allowed") and the menu-bar
     microphone dot comes and goes;
  2. after `aurora-app ctl set-privacy kind=microphone app=appvoltest allow=0`: Aurora mutes its capture substream
     ("denied"), the recording is silent, a notice says why;
  3. System Settings > Privacy & Security lists appvoltest under Microphone; its switch turns it back on; the tone is back;
then the camera (desk3b: per-open refusal; kernel option vcam = the virtual test camera, /bin/camtest = campriv_user.c):
  4. camtest streams /dev/video0 (the green camera dot); a user cannot set kernel camera rules (EPERM); `set-privacy
     kind=camera app=camtest allow=0` -> Aurora hands the rule to the kernel, which revokes camtest's handle (ENODEV):
     camtest runs on (not stopped);
  5. camtest opens /dev/video0 again: EACCES from the kernel, Aurora's notice names it;
  6. allowed again: the open works;
no kernel or user fault.
"""
from pathlib import Path
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import desk_vm  # noqa: E402
import overlay_stage  # noqa: E402

OUT = ROOT / 'arch/x86_64/out'
argv = sys.argv[1:]
positional = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in ('--disk', '--smp'))]
WORK = Path(positional[0]) if positional else Path(r'D:\nexustest\wave3\ws_desk3_runs\privacy')
DISK = Path(argv[argv.index('--disk') + 1]) if '--disk' in argv else Path(r'D:\nexustest\wave3\ws_desk3_disk\desktop64.img')
SMP = int(argv[argv.index('--smp') + 1]) if '--smp' in argv else 2
ACCEL = 'tcg' if '--tcg' in argv else 'whpx'
checks = []


def check(name, ok, detail=''):
    checks.append((name, bool(ok))); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)


def seen(vm, pattern, mark, seconds):
    try: return vm.wait(pattern, mark, seconds, fail=None)
    except TimeoutError: return None


SCRIPT = r'''#!/bin/sh
sleep 3
echo "[64] PRTEST STEP 1"; /bin/appvoltest record 3
/bin/aurora-app ctl set-privacy kind=microphone app=appvoltest allow=0
echo "[64] PRTEST STEP 2"; /bin/appvoltest record 3
/bin/aurora-app settings privacy
echo "[64] PRTEST STEP 3"; /bin/appvoltest record 3
echo "[64] PRTEST STEP 4"; /bin/camtest rules; /bin/camtest hold 10 & sleep 5
/bin/aurora-app ctl set-privacy kind=camera app=camtest allow=0
wait
echo "[64] PRTEST STEP 5"; /bin/camtest open; sleep 4
/bin/aurora-app ctl set-privacy kind=camera app=camtest allow=1
echo "[64] PRTEST STEP 6"; /bin/camtest open
echo "[64] PRTEST DONE"
'''
WORK.mkdir(parents=True, exist_ok=True)
stage_dir = WORK / 'stage'; stage_dir.mkdir(exist_ok=True); overlay = stage_dir / 'overlay.qcow2'; overlay.unlink(missing_ok=True)
overlay_stage.stage(DISK, overlay, {'sbin/init': OUT / 'desktop.elf', 'bin/aurora-app': OUT / 'aurora_app.elf', 'bin/appvoltest': OUT / 'appvol_user.elf', 'bin/camtest': OUT / 'campriv_user.elf',
                                    'nexus/desktop.args': b'--aurora\n/bin/sh\n/home/nexus/prtest.sh\n', 'home/nexus/prtest.sh': SCRIPT.encode()})
vm = desk_vm.DeskVm(WORK, DISK, heads=1, accel=ACCEL, smp=SMP, usb=True, vnc_heads=[], overlay=overlay,
                    extra=('-audiodev', 'none,id=snd0', '-device', 'intel-hda', '-device', 'hda-duplex,audiodev=snd0',
                           '-fw_cfg', 'name=opt/nexus/cmdline,string=snd.test-capture=tone vcam'))
try:
    vm.wait(r'\[64\] AURORA READY', seconds=300)
    s1 = vm.wait(r'PRTEST STEP 1', seconds=60, fail=None); mark = s1.end() if s1 else 0
    on = seen(vm, r'AURORA PRIVACY microphone in use on', mark, 20); time.sleep(.8); vm.shot('recording')
    al = seen(vm, r'AURORA PRIVACY microphone allowed app=appvoltest pid=\d+ card=(\d+) sub=(\d+)', mark, 20)
    r1 = seen(vm, r'APPVOL RECORD frames=(\d+) peak=(\d+)', mark, 30); off = seen(vm, r'AURORA PRIVACY microphone in use off', mark, 20)
    check('allowed: the recording holds the tone, the recorder is reported, the microphone dot comes and goes', al and r1 and int(r1.group(2)) > 1000 and on and off, (al and al.group(0), r1 and r1.group(0), bool(on), bool(off)))
    s2 = vm.wait(r'PRTEST STEP 2', mark, 60, fail=None); mark = mark + s2.end() if s2 else mark   # (match positions are relative to mark)
    de = seen(vm, r'AURORA PRIVACY microphone denied app=appvoltest', mark, 20); r2 = seen(vm, r'APPVOL RECORD frames=(\d+) peak=(\d+)', mark, 30)
    check('denied (set-privacy): Aurora mutes the recorder, the recording is silent', de and r2 and int(r2.group(2)) < 50, (de and de.group(0), r2 and r2.group(0)))
    w = vm.wait(r'AURORA WINDOW app=nexus.settings title=[^\n]* x=(-?\d+) y=(-?\d+)', mark, 60, fail=None); time.sleep(2.5); vm.shot('privacy-page')
    wx, wy = (int(w.group(1)), int(w.group(2))) if w else (512, 204); px, py = wx + 1 + 201, wy + 29
    # the page (aurora_settings_privacy.c, no Screen Recording entries): list 126, field 126+34+16=176, Microphone title
    # 176+48=224, its first row 250 (30 high), the switch at x 540
    target = py + 250 + 12
    mark2 = len(vm.text()); vm.goto(px + 560, target); time.sleep(.3); vm.click(); time.sleep(.5); vm.shot('privacy-switch')
    sw = seen(vm, r'AURORA PRIVACY settings microphone appvoltest allow=1 ok=1', mark2, 10)
    vm.goto(wx + 15, wy + 14); time.sleep(.3); vm.click()
    s3 = vm.wait(r'PRTEST STEP 3', mark, 60, fail=None); mark = mark + s3.end() if s3 else mark
    r3 = seen(vm, r'APPVOL RECORD frames=(\d+) peak=(\d+)', mark, 30)
    check('Settings > Privacy & Security lists it under Microphone; its switch allows it again (the tone is back)', sw and r3 and int(r3.group(2)) > 1000, (target, bool(sw), r3 and r3.group(0)))
    # -- the camera (desk3b): per-open refusal by the kernel, open handles revoked, the program not stopped
    s4 = vm.wait(r'PRTEST STEP 4', mark, 60, fail=None); mark = mark + s4.end() if s4 else mark
    rules = seen(vm, r'CAMTEST rules count=(\d+) errno=0 set=(\d+) clear=(\d+)', mark, 20)
    check('camera: a user cannot set the kernel camera rules (EPERM), the refusal count is readable', rules and rules.group(2) == '1' and rules.group(3) == '1', rules and rules.group(0))
    streaming = seen(vm, r'CAMTEST streaming', mark, 20); dot = seen(vm, r'AURORA PRIVACY camera in use on', mark, 20)
    pushed = seen(vm, r'AURORA PRIVACY camera rules uid=1000 denied=1 kernel=1', mark, 30)
    revoked = seen(vm, r'V4L2 camera revoked: camtest', mark, 30)
    after = seen(vm, r'CAMTEST revoked frames=(\d+) errno=(\d+)', mark, 30)
    alive = seen(vm, r'CAMTEST alive frames=(\d+) revoked=1', mark, 30)
    killed = re.search(r'AURORA PRIVACY camera denied app=camtest pid=\d+ stopped', vm.text()[mark:])
    check('camera: denied while streaming -> the kernel revokes the handle (ENODEV), the program runs on (not stopped)',
          streaming and dot and pushed and revoked and after and int(after.group(1)) > 0 and after.group(2) == '19' and alive and not killed,
          (bool(streaming), bool(dot), bool(pushed), bool(revoked), after and after.group(0), alive and alive.group(0), bool(killed)))
    s5 = vm.wait(r'PRTEST STEP 5', mark, 60, fail=None); mark = mark + s5.end() if s5 else mark
    refused = seen(vm, r'CAMTEST open errno=(\d+)', mark, 20); kernel = seen(vm, r'V4L2 camera refused: camtest', mark, 20)
    notice = seen(vm, r'AURORA PRIVACY camera refused app=camtest uid=1000 opens=\d+', mark, 20)
    check('camera: a denied program\'s open is refused per open (EACCES), Aurora names it in a notice', refused and refused.group(1) == '13' and kernel and notice,
          (refused and refused.group(0), bool(kernel), bool(notice)))
    s6 = vm.wait(r'PRTEST STEP 6', mark, 60, fail=None); mark = mark + s6.end() if s6 else mark
    again = seen(vm, r'CAMTEST open (ok|errno=\d+)', mark, 20)
    check('camera: allowed again -> the open works', s6 and again and again.group(1) == 'ok', again and again.group(0))
    seen(vm, r'PRTEST DONE', 0, 30)
    log = vm.text()
    check('no kernel or user fault', 'KERNEL_FAULT' not in log and 'USER_FAULT' not in log, re.findall(r'[^\n]*_FAULT[^\n]*', log)[:3])
except Exception as error:   # noqa: BLE001
    check('test ran to the end', False, repr(error))
finally:
    vm.close(); overlay.unlink(missing_ok=True)
ok = checks and all(c[1] for c in checks)
print('RESULT', 'PASS' if ok else 'FAIL', len(checks), 'checks', flush=True)
sys.exit(0 if ok else 1)
