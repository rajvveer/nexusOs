"""kernel.org rseq selftests on NexusOS (kabi3, wave 3).

tools/testing/selftests/rseq of Linux v6.12.1 (files fetched from git.kernel.org, pinned in arch/x86_64/kabi3-lock.json),
cross-built for the guest's glibc with zig cc (tests/conformance/build_rseq.py; rseq.c linked into each
test). This script copies apps64.img, installs the tests to /opt/rseq and boots the native kernel with
/nexus/test-kabi3 + /nexus/kabi3-only=rseqst once per CPU count: /bin/kabi3 (root, pid 1) runs the basic tests,
run_param_test.sh's default parameters, its loop injection and one pass of its yield/kill/sleep injection
("[64] RSEQST <command> PASS|FAIL|TIMEOUT"). Every run must pass and the VM must stay up.
Usage: python -I tests/test_x64_rseqst.py WORKDIR [RSEQ_BIN_DIR (default $NEXUS_CONFORMANCE/rseq/bin, uringex/bin)] [--cpus 1,2,4] [--accel whpx|tcg] [--ext4 MIB]
       [--area uringex --dest opt/uringex]: the same for liburing's example programs (build_uring_examples.py)
"""
from pathlib import Path
import importlib.util
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests')); import nexus_paths  # noqa: E402
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
args = sys.argv[1:]
def option(name, default):
    if name in args: i = args.index(name); value = args[i + 1]; del args[i:i + 2]; return value
    return default
cpus = [int(c) for c in option('--cpus', '1,2,4').split(',')]; accel = option('--accel', 'whpx'); ext4_mb = int(option('--ext4', '0'))   # an ext4 root of that size
area = option('--area', 'rseqst'); dest = option('--dest', 'opt/rseq')   # another /bin/kabi3 area and install folder
WORK = Path(args[0]); BIN = Path(args[1]) if len(args) > 1 else nexus_paths.conformance() / ('uringex' if area == 'uringex' else 'rseq') / 'bin'; WORK.mkdir(parents=True, exist_ok=True)
spec = importlib.util.spec_from_file_location('fatput', ROOT / 'userland/fatput.py'); fatput = importlib.util.module_from_spec(spec); spec.loader.exec_module(fatput)
disk = WORK / 'rseqst.img'
shutil.copyfile(OUT / 'apps64.img', disk)
(WORK / 'marker').write_bytes(b'1'); (WORK / 'only').write_text(area)
batch = ['fatput', str(disk), 'put', str(WORK / 'marker'), 'nexus/test-kabi3', 'put', str(WORK / 'only'), 'nexus/kabi3-only', 'mkdir', dest]
for t in sorted(BIN.iterdir()): batch += ['put', str(t), dest + '/' + t.name]
fatput.main(batch)
if ext4_mb:
    spec2 = importlib.util.spec_from_file_location('fat2ext4', ROOT / 'userland/fat2ext4.py'); fat2ext4 = importlib.util.module_from_spec(spec2); spec2.loader.exec_module(fat2ext4)
    ext = WORK / 'rseqst-ext4.img'; ext.unlink(missing_ok=True); fat2ext4.convert(str(disk), str(ext), size_mib=ext4_mb); disk.unlink(); disk = ext
ok = True
for n in cpus:
    serial = WORK / f'rseqst-smp{n}.log'; serial.unlink(missing_ok=True)
    command = [QEMU, '-m', '2048', '-smp', str(n),
               '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on', '-drive', f'file={disk},format=raw,if=ide',
               '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
               '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
    command[1:1] = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+rdrand,+ssse3,+sse4.1,+sse4.2,+popcnt,+aes,+pclmulqdq,+xsave,+avx,+avx2,+fma,+f16c,+bmi1,+bmi2,+movbe,+abm,+smep,+smap'] \
        if accel == 'whpx' else ['-cpu', 'max']
    started = time.monotonic()
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try: process.communicate(timeout=5400)
    except subprocess.TimeoutExpired: process.kill(); process.communicate(); print(f'FAIL smp{n}: timed out')
    log = serial.read_text(errors='replace')
    total = [l for l in log.splitlines() if l.startswith('[64] RSEQST TOTAL')]
    bad = [l for l in log.splitlines() if l.startswith('[64] RSEQST /') and l.split()[-5] != 'PASS']
    faults = [l for l in log.splitlines() if 'KERNEL_FAULT' in l or 'uncontained' in l]
    if area != 'rseqst':   # another area: its PASS line and no failure
        total = [l for l in log.splitlines() if l.startswith('[64] KABI3 PASS')]; bad = [l for l in log.splitlines() if 'KABI3 FAIL' in l]
    fine = bool(total) and not bad and not faults
    ok = ok and fine
    print(f'{"PASS" if fine else "FAIL"} smp{n}: {total[0][5:] if total else "no total"} ({time.monotonic() - started:.0f} s)')
    for l in (bad + faults)[:10]: print('  ', l)
disk.unlink(missing_ok=True)
print('PASS rseq selftests' if ok else 'FAIL rseq selftests'); sys.exit(0 if ok else 1)
