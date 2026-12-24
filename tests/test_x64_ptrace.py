"""ptrace(2) campaign (app3b, wave 3b): arch/x86_64/ptrace_user.c (/bin/ptrace64 on apps64.img, kernel campaign
/nexus/test-ptrace, as root; its refusal cases drop to uid 1000).

    python -I tests/test_x64_ptrace.py WORK [--only smp1,smp2,whpx1,whpx2,ext4] [--kernel release|debug]

Boots: TCG -cpu max on 1 and 2 CPUs (QEMU emulates the debug registers, MOV SS shadow included) and WHPX on 1 and 2
CPUs (the host CPU's own #DB, single step and hardware breakpoints), and WHPX on 2 CPUs with the ext4 root (the
set-user-ID case needs a file system with modes: tmpfs or ext4). Each boot must print "[64] PTRACE ALL PASSED",
"[64] PTRACE CAMPAIGN DONE" and the kernel's page check, with no KERNEL_FAULT and no kguard containment. The cases
are listed in ptrace_user.c's header (stops, events, registers, breakpoints incl. the page-cache check, SEIZE /
INTERRUPT / LISTEN, threads, EXITKILL, CVE-2018-1000199 / CVE-2018-8897 probes, uid 1000 refusals, set-ID exec, the
attach storm of Wine's server, threads asleep in system calls, seccomp and vfork events, /proc/PID/auxv). --kernel debug: the lock-checking kernel of
`build.py build --debug` (a lock report fails the boot)."""
from pathlib import Path
import argparse, importlib.util, re, shutil, subprocess, sys

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
WHPX_CPU = 'qemu64,+rdrand,+ssse3,+sse4.1,+sse4.2,+popcnt,+aes,+xsave,+avx,+avx2,+smep,+smap'
ap = argparse.ArgumentParser(); ap.add_argument('work', type=Path)
ap.add_argument('--only', default='smp1,smp2,whpx1,whpx2,ext4')
ap.add_argument('--kernel', default='release', choices=('release', 'debug'))
args = ap.parse_args(); args.work.mkdir(parents=True, exist_ok=True)


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


fatput = module('fatput', ROOT / 'userland/fatput.py'); ext4lib = module('ext4lib', ROOT / 'userland/ext4lib.py')


def boot(tag, accel, cpu, smp, root):
    disk = args.work / (tag + '.img'); shutil.copyfile(OUT / ('apps64-ext4.img' if root == 'ext4' else 'apps64.img'), disk)
    if root == 'ext4':
        fs = ext4lib.Writer(str(disk)); fs.ensure_dir(['nexus'], 0o755, 0, 0); fs.put_bytes(b'1', 'nexus/test-ptrace', 0o644, 0, 0); fs.close()
    else:
        marker = args.work / 'marker'; marker.write_bytes(b'1'); fatput.main(['fatput', str(disk), 'put', str(marker), 'nexus/test-ptrace'])
    serial = args.work / (tag + '.log'); serial.unlink(missing_ok=True)
    command = [QEMU, *accel, '-cpu', cpu, '-m', '1024', '-smp', str(smp), '-drive', f'file={OUT / ("nexus64-debug.img" if args.kernel == "debug" else "nexus64.img")},format=raw,if=floppy,readonly=on',
               '-drive', f'file={disk},format=raw,if=ide', '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
               '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
    p = subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try: p.wait(timeout=900)
    except subprocess.TimeoutExpired: p.kill(); p.wait()
    log = serial.read_text(errors='replace') if serial.exists() else ''
    disk.unlink(missing_ok=True)
    return p.returncode, log


WHPX = ['-accel', 'whpx,kernel-irqchip=off']
runs = {'smp1': (['-accel', 'tcg'], 'max', 1, 'fat'), 'smp2': (['-accel', 'tcg'], 'max', 2, 'fat'),
        'whpx1': (WHPX, WHPX_CPU, 1, 'fat'), 'whpx2': (WHPX, WHPX_CPU, 2, 'fat'), 'ext4': (WHPX, WHPX_CPU, 2, 'ext4')}
failed = []
for tag in [t for t in args.only.split(',') if t]:
    code, log = boot('ptrace-' + tag, *runs[tag])
    lines = re.findall(r'^\[64\] PTRACE .*$', log, re.M)
    for line in lines: print('   ', line.strip()[:220], flush=True)
    for line in log.splitlines():
        if 'KERNEL_FAULT' in line or 'kguard' in line or 'WATCHDOG' in line or 'PANIC' in line or 'KDEBUG BUG' in line: print('   !', line.strip()[:220], flush=True)
    results = dict(re.findall(r'^\[64\] PTRACE (\S+) (PASS|FAIL)(?: |$)', log, re.M))
    ok = (code == 33 and '[64] PTRACE ALL PASSED' in log and '[64] PTRACE CAMPAIGN DONE' in log and 'KERNEL_FAULT' not in log and 'KDEBUG BUG' not in log and
          'kguard: killed' not in log and 'ptrace campaign pages reclaimed' in log and len(results) >= 32 and
          (tag != 'ext4' or 'set-user-ID file on' in log))
    print(('PASS ' if ok else 'FAIL ') + tag + ' (%d cases, %d failed, exit %s)' % (len(results), sum(v == 'FAIL' for v in results.values()), code), flush=True)
    if not ok: failed.append(tag); print(log[-2500:])
print('RESULT', 'PASS' if not failed else 'FAIL ' + ','.join(failed), flush=True)
sys.exit(1 if failed else 0)
