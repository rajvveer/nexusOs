"""Pipes that block: a blocked read or write first waits a moment for the other end (process.c task_wait_briefly),
then sleeps. Nothing may be lost, reordered, split or left asleep.

Boots the native kernel with arch/x86_64/pipewait_user.c as /sbin/init on a private copy of apps64.img, once per CPU
count: a 48 MiB stream in random chunks, 120000 atomic records from three writers to three readers, 100000 ping-pong
round trips between two processes, a late writer and a late reader (real sleeps), and blocked calls ended by a signal,
by end of file and by EPIPE.
Usage: python -I tests/test_x64_pipewait.py [WORKDIR] [--smp 1,2,4] [--whpx] [--out OUTDIR]
--out boots another build's nexus64.img/apps64.img (to compare kernels with the same program).
"""
from pathlib import Path
import importlib.util
import re
import shutil
import subprocess
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent)); import nexus_paths  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
argv = sys.argv[1:]
SMP, OUT = '1,2,4', ROOT / 'arch/x86_64/out'
if '--smp' in argv: i = argv.index('--smp'); SMP = argv[i + 1]; del argv[i:i + 2]
if '--out' in argv: i = argv.index('--out'); OUT = Path(argv[i + 1]); del argv[i:i + 2]
args = [a for a in argv if not a.startswith('--')]
WORK = Path(args[0]) if args else nexus_paths.runs('native64-pipewait')
WORK.mkdir(parents=True, exist_ok=True)
subprocess.run([str(ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'), 'cc', '-target', 'x86_64-linux-gnu.2.36', '-O2', '-fPIE', '-pie',
                '-pthread', '-Wall', '-Wextra', '-Werror', str(ROOT / 'arch/x86_64/pipewait_user.c'), '-o', str(WORK / 'pipewait-user.elf')], check=True)
spec = importlib.util.spec_from_file_location('fatput', ROOT / 'userland/fatput.py')
fatput = importlib.util.module_from_spec(spec); spec.loader.exec_module(fatput)
whpx = '--whpx' in sys.argv
accel = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+rdrand,+smep,+smap'] if whpx else ['-accel', 'tcg,thread=multi', '-cpu', 'max']
EXPECTED = ('[pipewait] PASS stream of 48 MiB', '[pipewait] PASS 120000 atomic records', '[pipewait] PASS 100000 ping-pong round trips',
            '[pipewait] PASS a late writer and a late reader', '[pipewait] PASS a blocked call ends with EINTR', '[pipewait] PIPE WAIT CAMPAIGN PASSED')
for cpus in [int(n) for n in SMP.split(',')]:
    disk = WORK / 'disk.img'; shutil.copyfile(OUT / 'apps64.img', disk)
    fatput.main(['fatput', str(disk), 'put', str(WORK / 'pipewait-user.elf'), 'sbin/init'])
    serial = WORK / f'serial-smp{cpus}.log'; serial.unlink(missing_ok=True)
    command = [r'C:\Program Files\qemu\qemu-system-x86_64.exe', *accel, '-m', '512', '-smp', str(cpus),
               '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on',
               '-drive', f'file={disk},format=raw,if=ide', '-boot', 'a', '-display', 'none',
               '-vga', 'none', '-device', 'virtio-vga', '-serial', f'file:{serial}', '-no-reboot',
               '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
    try:
        result = subprocess.run(command, capture_output=True, timeout=500)
    except subprocess.TimeoutExpired:
        raise AssertionError(f'pipe wait campaign timed out on {cpus} CPUs\n' + serial.read_text(errors='replace')[-4000:])
    log = serial.read_text(errors='replace')
    disk.unlink(missing_ok=True)  # keep only the logs
    for line in log.splitlines():
        if '[pipewait]' in line or 'KERNEL_FAULT' in line: print(f'  smp{cpus}', line)
    assert result.returncode == 33 and '[64] INIT SESSION RETURNED' in log, (cpus, result.returncode, result.stdout, log[-4000:])
    for expected in EXPECTED: assert expected in log, (cpus, expected, log[-4000:])
    for forbidden in ('[pipewait] FAIL', 'CAMPAIGN FAILED', 'KERNEL_FAULT', 'USER_FAULT', '[64] FAIL:', 'uncontained'):
        assert forbidden not in log.split('[pipewait]', 1)[1], (cpus, forbidden, log[-4000:])
    each = re.search(r'round trips, (\d+) ns each', log)
    print(f'PASS pipe wait campaign on {cpus} CPU{"s" if cpus > 1 else ""} ({"WHPX" if whpx else "TCG"}): ping-pong {each.group(1)} ns a round trip')
print(f'PASS native pipes ({"WHPX" if whpx else "TCG"}, CPUs {SMP}): streams, atomic records, ping-pong, real sleeps and interrupted calls')
