"""Privilege-audit regressions and kernel self-protection (sec3, wave 3).

python -I tests/test_x64_audit.py WORK [--perf-runs 3] [--no-perf]

1. /nexus/test-audit campaign (arch/x86_64/audit_user.c as root, children as uid 1000/1001) under TCG -cpu max with
   `kguard.probe`, on 1 and 2 CPUs: nftables without CAP_NET_ADMIN, setpriority/sched_* on other users' processes and
   priority raises, /proc/PID/oom_score_adj of another user, seat devices for a background user, TUN creation by the
   desktop owner - all refused now; hardened usercopy refuses kernel text and past-the-stack copies; the boot log shows
   the IDT and the stack-protector guard made read-only after init.
2. Cost (WHPX, interleaved pairs): the same campaign's `audit64 p` syscall timings with hardened usercopy on and with
   `hardened_usercopy=off`; prints the median per-call overhead."""
from pathlib import Path
import argparse, importlib.util, re, shutil, statistics, subprocess, sys, time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
ap = argparse.ArgumentParser(); ap.add_argument('work', type=Path); ap.add_argument('--perf-runs', type=int, default=3); ap.add_argument('--no-perf', action='store_true')
args = ap.parse_args(); args.work.mkdir(parents=True, exist_ok=True)
spec = importlib.util.spec_from_file_location('audit_fatput', ROOT / 'userland/fatput.py'); fatput = importlib.util.module_from_spec(spec); spec.loader.exec_module(fatput)
WHPX_CPU = 'qemu64,+rdrand,+ssse3,+sse4.1,+sse4.2,+popcnt,+aes,+xsave,+avx,+avx2,+smep,+smap'

def boot(tag, accel, cpu, smp, cmdline):
    disk = args.work / (tag + '.img'); shutil.copyfile(OUT / 'apps64.img', disk)
    marker = args.work / 'marker'; marker.write_bytes(b'1'); fatput.main(['fatput', str(disk), 'put', str(marker), 'nexus/test-audit'])
    serial = args.work / (tag + '.log'); serial.unlink(missing_ok=True)
    command = [QEMU, *accel, '-cpu', cpu, '-m', '1024', '-smp', str(smp), '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on',
               '-drive', f'file={disk},format=raw,if=ide', '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
               '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4',
               '-fw_cfg', 'name=opt/nexus/cmdline,string=' + cmdline]
    p = subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try: p.wait(timeout=300)
    except subprocess.TimeoutExpired: p.kill(); p.wait()
    log = serial.read_text(errors='replace') if serial.exists() else ''
    disk.unlink(missing_ok=True)
    return p.returncode, log

failed = []
for smp in (1, 2):
    tag = f'audit-smp{smp}'
    code, log = boot(tag, ['-accel', 'tcg'], 'max', smp, 'kguard.probe')
    for line in log.splitlines():
        if 'AUDIT' in line or 'USERCOPY' in line or 'ro_after_init' in line or 'read-only after init' in line or 'FAULT' in line: print('   ', line.strip()[:200])
    ok = (code == 33 and '[64] AUDIT ALL PASSED' in log and '[64] AUDIT CAMPAIGN PASSED' in log and 'KERNEL_FAULT' not in log and
          'IDT and stack-protector guard read-only after init' in log and 'hardened usercopy: kernel text' in log and
          log.count('[64] USERCOPY blocked') >= 2)
    print(('PASS ' if ok else 'FAIL ') + tag, flush=True)
    if not ok: failed.append(tag); print(log[-3000:])

if not args.no_perf:
    samples = {'on': [], 'off': []}
    for run in range(args.perf_runs):
        for mode in ('on', 'off'):
            code, log = boot(f'perf-{mode}-{run}', ['-accel', 'whpx,kernel-irqchip=off'], WHPX_CPU, 1, 'hardened_usercopy=' + mode)
            m = re.search(r'AUDIT PERF getrandom16_ns=(\d+) read64_ns=(\d+) getppid_ns=(\d+) fstat_ns=(\d+)', log)
            if code != 33 or not m: failed.append(f'perf-{mode}-{run}'); print(log[-2000:]); continue
            samples[mode].append(tuple(int(x) for x in m.groups()))
    names = ('getrandom16', 'read64', 'getppid', 'fstat')
    if samples['on'] and samples['off']:
        for i, name in enumerate(names):
            on = statistics.median(s[i] for s in samples['on']); off = statistics.median(s[i] for s in samples['off'])
            print(f'  PERF {name}: hardened usercopy on {on:.0f} ns, off {off:.0f} ns, overhead {on - off:+.0f} ns ({(on - off) / off * 100:+.1f}%)', flush=True)
for leftover in args.work.glob('*.img'): leftover.unlink(missing_ok=True)
print(('FAIL audit: ' + ','.join(failed)) if failed else 'PASS audit: privilege fixes, hardened usercopy, ro_after_init', flush=True)
sys.exit(1 if failed else 0)
