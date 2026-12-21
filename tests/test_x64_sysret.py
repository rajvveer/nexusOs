"""SYSCALL return paths: user registers and flags after a system call, with SYSRET and IRETQ returns mixed.

Boots the native kernel with arch/x86_64/sysret_user.c as /sbin/init on a private copy of apps64.img. The program
makes system calls with every register and flag loaded with a pattern and checks what comes back: alone, from four
threads under a timer signal, single-stepped, and in a forked child.
Usage: python -I tests/test_x64_sysret.py [WORKDIR] [--smp N] [--whpx] [--out OUTDIR]
--out boots another build's nexus64.img/apps64.img (to compare kernels with the same program).
"""
from pathlib import Path
import importlib.util
import shutil
import subprocess
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent)); import nexus_paths  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
argv = sys.argv[1:]
SMP, OUT = 4, ROOT / 'arch/x86_64/out'
if '--smp' in argv: i = argv.index('--smp'); SMP = int(argv[i + 1]); del argv[i:i + 2]
if '--out' in argv: i = argv.index('--out'); OUT = Path(argv[i + 1]); del argv[i:i + 2]
args = [a for a in argv if not a.startswith('--')]
WORK = Path(args[0]) if args else nexus_paths.runs('native64-sysret')
WORK.mkdir(parents=True, exist_ok=True)
subprocess.run([str(ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'), 'cc', '-target', 'x86_64-linux-gnu.2.36', '-O2', '-fPIE', '-pie',
                '-pthread', '-Wall', '-Wextra', '-Werror', str(ROOT / 'arch/x86_64/sysret_user.c'), '-o', str(WORK / 'sysret-user.elf')], check=True)
spec = importlib.util.spec_from_file_location('fatput', ROOT / 'userland/fatput.py')
fatput = importlib.util.module_from_spec(spec); spec.loader.exec_module(fatput)
disk = WORK / 'disk.img'; shutil.copyfile(OUT / 'apps64.img', disk)
fatput.main(['fatput', str(disk), 'put', str(WORK / 'sysret-user.elf'), 'sbin/init'])
serial = WORK / 'serial.log'; serial.unlink(missing_ok=True)
accel = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+rdrand,+smep,+smap'] if '--whpx' in sys.argv else ['-accel', 'tcg,thread=multi', '-cpu', 'max']
command = [r'C:\Program Files\qemu\qemu-system-x86_64.exe', *accel, '-m', '512', '-smp', str(SMP),
           '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on',
           '-drive', f'file={disk},format=raw,if=ide', '-boot', 'a', '-display', 'none',
           '-vga', 'none', '-device', 'virtio-vga', '-serial', f'file:{serial}', '-no-reboot',
           '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
try:
    result = subprocess.run(command, capture_output=True, timeout=400)
except subprocess.TimeoutExpired:
    raise AssertionError('sysret campaign timed out\n' + serial.read_text(errors='replace')[-6000:])
log = serial.read_text(errors='replace')
disk.unlink(missing_ok=True)  # keep only the log
for line in log.splitlines():
    if '[sysret]' in line or 'KERNEL_FAULT' in line: print(line)
assert result.returncode == 33 and '[64] INIT SESSION RETURNED' in log, (result.returncode, result.stdout, log[-6000:])
for expected in ('[sysret] PASS registers, flags, RCX and R11 across 200000 system calls', 'system calls on 4 threads under',
                 '[sysret] PASS single-step across 500 system calls', '[sysret] PASS forked child', '[sysret] SYSRET CAMPAIGN PASSED'):
    assert expected in log, (expected, log[-6000:])
# the kernel logs every user trap; the 500 single-step traps (vector 1) are the only ones this program may cause
faults = [line for line in log.splitlines() if 'USER_FAULT' in line]
assert len(faults) == 500 and all('vector=0x0000000000000001 ' in line for line in faults), (len(faults), faults[:3])
for forbidden in ('[sysret] FAIL', 'CAMPAIGN FAILED', 'KERNEL_FAULT', '[64] FAIL:', 'uncontained'):
    assert forbidden not in log.split('[sysret]', 1)[1], (forbidden, log[-6000:])
print(f'PASS native SYSCALL return paths ({"WHPX" if "--whpx" in sys.argv else "TCG"}, {SMP} CPUs): registers and flags intact '
      'across plain, threaded-under-signals, single-stepped and forked-child system calls')
