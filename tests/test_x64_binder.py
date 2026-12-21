"""Android binder IPC campaign.

Boots the native kernel with /nexus/test-binder on a private copy of apps64.img. The kernel runs /bin/binder64
(arch/x86_64/binder_user.c): a context manager, an "echo" service and a client talk over /dev/binder the way
Android's libbinder, servicemanager and services do (handle 0, object translation, file descriptors, scatter-gather,
nested and one-way calls, looper threads, reference counts, death notifications, /dev/hwbinder as a second context).
The kernel then checks that every page came back. Runs with one and with two CPUs.

Usage: python -I tests/test_x64_binder.py [WORKDIR]
"""
from pathlib import Path
import importlib.util
import shutil
import subprocess
import sys
import time
sys.path.insert(0, str(Path(__file__).resolve().parent)); import nexus_paths  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
WORK = Path(sys.argv[1]) if len(sys.argv) > 1 else nexus_paths.runs('native64-binder')
WORK.mkdir(parents=True, exist_ok=True)
spec = importlib.util.spec_from_file_location('fatput', ROOT / 'userland/fatput.py')
fatput = importlib.util.module_from_spec(spec); spec.loader.exec_module(fatput)

EXPECT = ['[64] BINDER ALL PASSED:', '[64] PASS BINDER:', '[64] PASS BINDER campaign pages reclaimed', '[64] BINDER CAMPAIGN PASSED']
FORBIDDEN = ('[64] FAIL', 'KERNEL_FAULT', '[64] BINDER FAIL', 'uncontained kernel exception', 'underflow')

for tag, smp in (('smp1', 1), ('smp2', 2)):
    disk = WORK / (tag + '-disk.img'); shutil.copyfile(OUT / 'apps64.img', disk)
    marker = WORK / 'marker'; marker.write_bytes(b'1')
    fatput.main(['fatput', str(disk), 'put', str(marker), 'nexus/test-binder'])
    serial = WORK / (tag + '.log'); serial.unlink(missing_ok=True)
    command = [QEMU, '-cpu', 'max', '-m', '512', '-smp', str(smp),
               '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on',
               '-drive', f'file={disk},format=raw,if=ide',
               '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
               '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
    started = time.monotonic()
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        output = process.communicate(timeout=180)[0]
    except subprocess.TimeoutExpired:
        process.kill(); output = process.communicate()[0]
        raise AssertionError(f'{tag}: timed out\n' + serial.read_text(errors='replace')[-6000:])
    log = serial.read_text(errors='replace')
    disk.unlink(missing_ok=True)
    for line in log.splitlines():
        if 'BINDER' in line or 'binder' in line or 'FAIL' in line or 'FAULT' in line:
            print(' ', line)
    assert process.returncode == 33, (tag, process.returncode, output, log[-6000:])
    for bad in FORBIDDEN:
        assert bad not in log, (tag, bad, log[-6000:])
    for text in EXPECT:
        assert text in log, (tag, 'missing: ' + text, log[-6000:])
    print(f'PASS {tag} (smp={smp}) in {time.monotonic() - started:.1f} s', flush=True)
print('PASS binder campaign: manager/service/client, fds, scatter-gather, nested, one-way, loopers, refcounts, death')
