"""liburing's own test suite on NexusOS (kabi3, wave 3).

The suite (liburing release tag, pinned in arch/x86_64/kabi3-lock.json) is cross-built for the guest's glibc with zig cc
(tests/conformance/build_liburing.py: library + test/helpers.c + every test/*.c, stripped .t files).
This script copies apps64.img, grows it, installs the .t files to /opt/uring and the current /bin/kabi3, converts it to
an ext4 root (hard links, large files, POSIX permissions as the tests assume) and boots the native kernel with /nexus/test-kabi3 + /nexus/kabi3-only=liburing: /bin/kabi3 (as root, pid 1) runs every test in
/tmp/suite with a 30 s timeout and prints "[64] SUITE <test> PASS|SKIP|FAIL|TIMEOUT". Exit codes as liburing's
runtests.sh: 0 pass, 77 skip, anything else (or a signal) fail. The VM must stay up (no kernel fault, no hang).
Usage: python -I tests/test_x64_liburing.py WORKDIR [SUITE_BIN_DIR (default $NEXUS_CONFORMANCE/liburing/bin)] [--smp N] [--accel tcg|whpx] [--expect-pass N] [--tests a,b] [--monitor PORT]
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
smp = int(option('--smp', '2')); accel = option('--accel', 'whpx'); expect_pass = int(option('--expect-pass', '0'))
only = [t for t in option('--tests', '').split(',') if t]; monitor = option('--monitor', '')   # a subset; an HMP port (sampling)
WORK = Path(args[0]); SUITE = Path(args[1]) if len(args) > 1 else nexus_paths.conformance() / 'liburing' / 'bin'
WORK.mkdir(parents=True, exist_ok=True)
def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m
fatput = module('fatput', ROOT / 'userland/fatput.py'); fat2ext4 = module('fat2ext4', ROOT / 'userland/fat2ext4.py')
fat = WORK / 'liburing-fat.img'; disk = WORK / 'liburing-ext4.img'   # an ext4 root: hard links, large files, POSIX modes
shutil.copyfile(OUT / 'apps64.img', fat)
subprocess.run([sys.executable, '-I', str(ROOT / 'storage.py'), '160', str(fat)], check=True, capture_output=True)
(WORK / 'marker').write_bytes(b'1'); (WORK / 'only').write_text('liburing')
tests = sorted(t for t in SUITE.glob('*.t') if not only or t.stem in only)
batch = ['fatput', str(fat), 'put', str(WORK / 'marker'), 'nexus/test-kabi3', 'put', str(WORK / 'only'), 'nexus/kabi3-only', 'mkdir', 'opt/uring']
for t in tests: batch += ['put', str(t), 'opt/uring/' + t.name]
fatput.main(batch)
disk.unlink(missing_ok=True); fat2ext4.convert(str(fat), str(disk), size_mib=640); fat.unlink(missing_ok=True)   # room for the tests' files
serial = WORK / 'liburing.log'; serial.unlink(missing_ok=True)
command = [QEMU, '-m', '2048', '-smp', str(smp),
           '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on', '-drive', f'file={disk},format=raw,if=ide',
           '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
           '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
if monitor: command += ['-monitor', f'tcp:127.0.0.1:{monitor},server,nowait']
command[1:1] = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+rdrand,+ssse3,+sse4.1,+sse4.2,+popcnt,+aes,+pclmulqdq,+xsave,+avx,+avx2,+fma,+f16c,+bmi1,+bmi2,+movbe,+abm,+smep,+smap'] \
    if accel == 'whpx' else ['-cpu', 'max']
started = time.monotonic()
process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
try:
    process.communicate(timeout=7200)
except subprocess.TimeoutExpired:
    process.kill(); process.communicate(); print('FAIL: the suite run timed out (VM hung?)')
disk.unlink(missing_ok=True)
log = serial.read_text(errors='replace')
results = [line.split()[2:4] for line in log.splitlines() if line.startswith('[64] SUITE ') and 'TOTAL' not in line]
total = [line for line in log.splitlines() if line.startswith('[64] SUITE TOTAL')]
summary = WORK / 'liburing-summary.txt'
summary.write_text('\n'.join(' '.join(r) for r in results) + '\n' + '\n'.join(total) + '\n')
for line in log.splitlines():
    if 'KERNEL_FAULT' in line or 'kguard' in line or 'uncontained' in line: print(' ', line)
print(total[0] if total else 'no total line', f'({time.monotonic() - started:.0f} s); per-test list: {summary}')
bad = [r[0] for r in results if len(r) > 1 and r[1] in ('FAIL', 'TIMEOUT')]
print('failed/timed out:', ' '.join(bad))
ok = bool(total) and 'KERNEL_FAULT' not in log and 'uncontained kernel exception' not in log
passed = sum(1 for r in results if len(r) > 1 and r[1] == 'PASS')
if not ok or passed < expect_pass: print('FAIL liburing suite'); sys.exit(1)
print(f'PASS liburing suite run: {passed} passed (expected at least {expect_pass})')
