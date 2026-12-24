"""The launcher's exact VM configuration (perf3, wave 3): `build.py desktop` runs WHPX with kernel-irqchip=on (the local APIC
inside the hypervisor) on an unthrottled QEMU (build.unthrottle), -smp desktop_cpu_count(), q35 + NVMe + e1000e + xHCI +
virtio-vga + AC'97 - tests/perf_vm.py builds that command line from build.py itself (desktop_cpu_options(launcher=True),
desktop_machine_options). Tests that do not unthrottle keep kernel-irqchip=off; this campaign covers what the user runs.

    python -I tests/test_x64_launcher_config.py WORK --disk DESKTOP.img [--rounds 3] [--qmp-port 4850] [--http-port 9250]

Each round:
  chrome   tests/perf_desktop.py --boots chrome --chrome-only-start --audio: Aurora READY, Chrome's session window
           (Spotlight -> AURORA WINDOW app=google-chrome), a local HTTPS page loaded and on screen, then a 440 Hz WebAudio
           tone for 8 s captured with QEMU's wav backend: one tone segment of >= 7 s, no 10 ms dropout, no discontinuity.
  power    Aurora READY, Chrome from the dock (session window), the power button -> Aurora's dialog -> Sleep: "mem" is
           suspend-to-idle with the launcher's kernel-irqchip=on (build.py desktop_cpu_options turns S3 off there; S3 with
           system_wakeup otherwise); a power-button press wakes it; Aurora saw post-freeze/post-suspend, its request returned 0; the screen (Chrome's window) is back. Then the dialog -> Restart:
           Aurora ends, the kernel resets (QEMU -no-reboot exits) and the same overlay boots again to AURORA READY.
Every boot fails on a kernel fault, a user-mode fault or a [64] FAIL line (PerfVm.check). The disk is never written
(qcow2 overlays in WORK, deleted afterwards). Results: WORK/launcher_config.json; exit status 0 when every round passed.
"""
from pathlib import Path
import argparse, json, re, subprocess, sys, time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE)); import perf_vm  # noqa: E402

parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('work', type=Path)
parser.add_argument('--disk', type=Path, required=True)
parser.add_argument('--rounds', type=int, default=3)
parser.add_argument('--qmp-port', type=int, default=4850)
parser.add_argument('--http-port', type=int, default=9250)
parser.add_argument('--only', choices=['chrome', 'power'])
parser.add_argument('--qemu-extra', default='', help='extra QEMU arguments for the power boots (experiments)')
args = parser.parse_args()
args.work.mkdir(parents=True, exist_ok=True)
build = perf_vm.build


def config_check(work):
    """The VM ran the launcher's configuration (cmd.json written by PerfVm)."""
    command = json.loads((work / 'cmd.json').read_text())
    if build.whpx_available():
        accel = command[command.index('-accel') + 1]
        assert accel == 'whpx,kernel-irqchip=' + build.whpx_irqchip(True), accel
    assert command[command.index('-smp') + 1] == str(build.desktop_cpu_count())
    return {'accel': command[command.index('-accel') + 1] if '-accel' in command else 'tcg', 'smp': command[command.index('-smp') + 1]}


def round_chrome(index):
    work = args.work / f'chrome-{index}'
    p = subprocess.run([sys.executable, '-I', str(HERE / 'perf_desktop.py'), str(work), '--disk', str(args.disk), '--boots', 'chrome',
                        '--chrome-only-start', '--audio', '--settle', '5', '--qmp-port', str(args.qmp_port), '--http-port', str(args.http_port)],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
    (args.work / f'chrome-{index}.log').write_text(p.stdout)
    result = json.loads((work / 'result.json').read_text())
    boot = result['boots'][0]
    assert not boot.get('error'), boot.get('error')
    r = {'config': config_check(work / 'chrome0'), 'aurora_ready_s': boot['boot'].get('aurora_ready_s'),
         'chrome_window_s': boot['chrome_start'].get('enter_to_window_s'), 'page_s': boot['chrome_start'].get('enter_to_page_pixels_s')}
    assert r['aurora_ready_s'] and r['chrome_window_s'] and r['page_s'], r
    tone = boot.get('tone') or {}
    assert tone.get('phase') is not None, 'the page never started its tone phase: ' + json.dumps(tone)
    capture = boot.get('audio_capture')
    assert isinstance(capture, list), capture
    segments = [s for s in capture if abs(s['frequency_hz'] - 440) <= 30 and s['duration_s'] >= 7.0]
    assert segments, 'no 440 Hz segment of >= 7 s in the capture: ' + json.dumps(capture)
    s = segments[0]
    assert s['dropout_windows_10ms'] == 0 and s['discontinuities'] == 0, 'tone glitched: ' + json.dumps(s)
    r['tone'] = {k: s[k] for k in ('duration_s', 'frequency_hz', 'dropout_windows_10ms', 'discontinuities', 'longest_silence_ms')}
    return r


def same_screen(a, b):
    """Fraction of 8x8-sampled pixels equal in two screendumps (the menu-bar clock may change)."""
    w, h = a.size; pa, pb = a.load(), b.load(); same = total = 0
    for y in range(40, h, 8):
        for x in range(0, w, 8): total += 1; same += pa[x, y] == pb[x, y]
    return same / total


def round_power(index):
    work = args.work / f'power-{index}'
    vm = perf_vm.PerfVm(work, args.disk, qmp_port=args.qmp_port, extra=args.qemu_extra.split())
    r = {'config': config_check(work), 'unthrottled': vm.unthrottled}
    keep = False
    try:
        vm.wait(r'AURORA READY', 0, 300); r['aurora_ready_s'] = round(vm.now(), 2); time.sleep(5)
        # Chrome from the dock (its icon: x = 864 of 1920 on the default dock, as test_x64_aurora_power)
        before = len(vm.text()); vm.home(864 * vm.width // 1920, vm.height - 40); vm.click()
        vm.wait(r'AURORA WINDOW app=google-chrome', before, 300); r['chrome_window_s'] = round(vm.now(), 2)
        time.sleep(15); vm.screendump(); awake = vm.image(); awake.save(work / 'before_sleep.png')
        # power button -> dialog -> Sleep ("mem": suspend-to-idle without firmware S3)
        before = len(vm.text()); vm.q.cmd('system_powerdown'); vm.wait(r'AURORA POWER dialog open', before, 60)
        time.sleep(.6); vm.tap('s')
        vm.wait(r'AURORA POWER request mem', before, 60)
        entered = vm.wait(r'\[64\] PM: (entering suspend-to-idle|suspend \(S3\) requested)', before, 90).group(1)
        s3 = entered.startswith('suspend')
        if s3:
            end = time.time() + 60
            while time.time() < end and vm.q.cmd('query-status')['status'] != 'suspended': time.sleep(.2)
        else: vm.wait(r'\[64\] PM: entering suspend-to-idle', before, 60)
        asleep = time.time(); time.sleep(6)
        vm.q.cmd('system_wakeup' if s3 else 'system_powerdown')   # S3: the firmware wake; s2idle: the power button
        woke = vm.wait(r'\[64\] PM: woke from (S3|suspend-to-idle after (\d+) ms)', before, 90)
        vm.wait(r'AURORA POWER pm-event post-(suspend|freeze)', before, 90)   # S3: post-suspend, suspend-to-idle: post-freeze
        vm.wait(r'AURORA POWER mem request returned 0', before, 90)
        time.sleep(4); vm.screendump(); back = vm.image(); back.save(work / 'after_wake.png')
        r['sleep'] = {'state': 'S3' if s3 else 's2idle', 'slept_s': round(time.time() - asleep, 1), 'woke': woke.group(0),
                      'screen_same': round(same_screen(awake, back), 3)}
        assert r['sleep']['screen_same'] >= 0.9, 'the screen did not come back after the wake: ' + json.dumps(r['sleep'])
        assert 'AURORA POWER dialog open' not in vm.text()[woke.end() + before:], 'the waking press opened the power dialog'
        # dialog -> Restart: Aurora ends, the kernel resets the machine (-no-reboot: QEMU exits)
        before = len(vm.text()); vm.q.cmd('system_powerdown'); vm.wait(r'AURORA POWER dialog open', before, 60)
        time.sleep(.6); vm.tap('r'); vm.wait(r'AURORA POWER dialog choice Restart', before, 30)
        end = time.time() + 180
        while vm.proc.poll() is None and time.time() < end: time.sleep(.5)
        assert vm.proc.poll() is not None, 'the machine did not restart'
        time.sleep(.5); log = vm.text()[before:]
        assert '[64] AURORA POWER restarting' in log and 'REBOOT syscall: restart' in log, log[-3000:]
        assert not re.search(r'KERNEL_FAULT|USER_FAULT|\[64\] FAIL', vm.text()), 'fault before the restart'
        r['restart'] = {'code': vm.proc.returncode}
        keep = True
    finally:
        vm.close(keep_overlay=keep)
    (work / 'serial-boot1.txt').write_text(vm.text(), encoding='utf-8', errors='replace')
    vm = perf_vm.PerfVm(work, args.disk, qmp_port=args.qmp_port, reuse_overlay=True, extra=args.qemu_extra.split())   # the same disk state boots again
    try:
        vm.wait(r'AURORA READY', 0, 300); r['reboot_aurora_ready_s'] = round(vm.now(), 2)
        time.sleep(3); vm.check()
    finally:
        vm.close()
    return r


results = []; failures = 0
for index in range(args.rounds):
    for name, run in (('chrome', round_chrome), ('power', round_power)):
        if args.only and name != args.only: continue
        t = time.time()
        try: r = run(index); r['pass'] = True
        except Exception as error:   # noqa: BLE001
            failures += 1; r = {'pass': False, 'error': f'{type(error).__name__}: {error}'[:3000]}
        r.update(round=index, kind=name, seconds=round(time.time() - t))
        results.append(r); print(('PASS' if r['pass'] else 'FAIL'), name, index, json.dumps({k: v for k, v in r.items() if k not in ('pass',)})[:600], flush=True)
        (args.work / 'launcher_config.json').write_text(json.dumps(results, indent=1))
print(f'LAUNCHER CONFIG {len(results) - failures}/{len(results)} passed', flush=True)
sys.exit(1 if failures else 0)
