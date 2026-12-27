"""Boot the native x86-64 target, assert isolation and reject unsupported CPUs.

    python -I tests/test_x64.py [WORK] [--only NAME,...] [--jobs N]

Every configuration is a virtual machine of its own, with its own copy of the disk, which it must not change:
  max small repeat      no disk; 256, 64, 128 MiB          no_long_mode no_nx    CPUs the kernel has to refuse
  disk ahci nvme        the disk campaign on each bus      no_entropy            a CPU without RDRAND and RDSEED
  ethernet              RTL8139, DHCP                      smp                   4 CPUs
  usbnet                e1000e, xHCI, USB HID and a hub    iso                   boot from the CD, screenshot
They run two at a time on a PC with four or more processors (--jobs; smp runs alone). One that fails does not stop the
others; the exit code is 1 then. The time limit is there for a hang only."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import argparse
import hashlib
import os
import shutil
import importlib.util
import subprocess
import sys
import time
import traceback
from PIL import Image
sys.path.insert(0, str(Path(__file__).resolve().parent)); import nexus_paths  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
QEMU = Path(r'C:\Program Files\qemu\qemu-system-x86_64.exe')
LIMIT = 300   # seconds for one machine
CASES = {   # CPU, memory, exit code
    'max': ('max', 256, 33), 'small': ('qemu64', 64, 33), 'repeat': ('max', 128, 33), 'ethernet': ('max', 128, 33), 'no_long_mode': ('qemu32', 128, 35),
    'no_nx': ('max,-nx', 128, 35), 'disk': ('max', 128, 33), 'no_entropy': ('max,-rdrand,-rdseed', 128, 33), 'smp': ('max', 256, 33),
    'ahci': ('max', 128, 33), 'nvme': ('max', 128, 33),   # q35 + AHCI / NVMe root disk
    'usbnet': ('max', 256, 33), 'iso': ('max', 128, None)}
NO_DISK = ('max', 'small', 'repeat', 'no_long_mode', 'no_nx')
parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('work', nargs='?', type=Path); parser.add_argument('--only', default='')
parser.add_argument('--jobs', type=int, default=2 if (os.cpu_count() or 1) >= 4 else 1)
options = parser.parse_args()
names = [name for name in options.only.split(',') if name] or list(CASES)
if any(name not in CASES for name in names): parser.error('no such configuration: ' + ', '.join(name for name in names if name not in CASES))
WORK = options.work or nexus_paths.runs('native64')
WORK.mkdir(parents=True, exist_ok=True)
spec=importlib.util.spec_from_file_location('qmp_local',ROOT/'tests/qmp_local.py')
qmp_local=importlib.util.module_from_spec(spec);spec.loader.exec_module(qmp_local)


def check_log(log, disk=False):
    assert '[64] ALL TESTS PASSED' in log, log
    assert '[64] FAIL' not in log and 'KERNEL_FAULT' not in log, log
    assert 'FILE_WRITEBACK failed' not in log and 'FILE_CACHE read failed' not in log and 'PAGE_IO' not in log, log
    assert log.count('[64] USER_FAULT') == (14 if disk else 6), log
    assert log.count('[64] USER PASS:') == (3 if disk else 2), log
    assert 'process pages reclaimed' in log and 'pointers above 4 GiB' in log, log
    assert 'physical page ownership/refcount cleanup' in log, log
    assert 'COW address spaces preserve parent memory and reclaim ownership' in log, log
    assert 'descriptor tables isolate handles and retain shared descriptions/pins' in log, log
    assert 'signal contexts isolate masks/pending state and retain handler ownership' in log, log
    assert 'credential namespaces: ID maps, capability isolation, irreversible drops and ownership' in log, log
    assert 'PID identities: namespace visibility, retained mappings, rollback and ownership' in log, log
    if disk:
        assert '[64] DISK TESTS PASSED' in log and '[64] DISK USER PASS:' in log, log
        assert '[64] FILE API PASS:' in log, log
        assert '[64] DYNAMIC ALL PASSED' in log and '[64] DYNAMIC sparse 1 TiB reservation PASS' in log, log
        assert log.count('[64] DYNAMIC ALL PASSED') == 3 and 'file mmap past EOF terminates with SIGBUS' in log, log
        assert '[64] DYNAMIC page reuse/zeroing PASS' in log and '[64] DYNAMIC VM boundary/protection errors PASS' in log, log
        assert '[64] SIGNAL ALL PASSED:' in log and log.count('Invalid signal frame;') == 2, log
        assert '[64] IPC ALL PASSED:' in log, log
        assert '[64] PROCESS ALL PASSED:' in log and 'timer/FPU and wait status PASS' in log, log
        assert '[64] EXEC IMAGE ISOLATION PASSED:' in log, log
        assert 'PROCESS execve and glibc posix_spawn PASS' in log and 'SA_RESTART PASS' in log, log
        assert '[64] THREAD ALL PASSED:' in log and 'thread group survives initial thread exit' in log, log
        assert 'exit_group unwinds blocked IPC/futex threads' in log and 'fatal thread signal terminates the whole process' in log, log
        assert '[64] PIPE ALL PASSED:' in log and 'default SIGPIPE termination' in log, log
        assert '[64] EVENT ALL PASSED:' in log, log
        assert '[64] EVENTFD PASS:' in log, log
        assert '[64] PPOLL PASS:' in log, log
        assert '[64] SLEEP PASS:' in log, log
        assert '[64] CPU CLOCK PASS:' in log, log
        assert '[64] PID ALL PASSED:' in log, log
        assert '[64] FS ALL PASSED:' in log, log
        assert '[64] SHMEM ALL PASSED:' in log, log
        assert '[64] LIMIT ALL PASSED:' in log and '[64] LIMIT MEMLOCK PASSED:' in log, log
        assert '[64] FILEMAP READONLY PASSED:' in log, log
        assert '[64] JIT ALL PASSED:' in log, log
        assert '[64] LOCK ALL PASSED:' in log, log
        assert '[64] STATFS API PASSED:' in log, log
        assert '[64] NAMESPACE ALL PASSED:' in log and 'no_new_privs and mapped auxv survive exec PASS' in log, log
        assert '[64] DEVICE PASS:' in log, log
        assert '[64] UNIX ALL PASSED:' in log, log


def machine(tag, *options):
    """The common part of a machine's command line, and its serial log."""
    serial = WORK / (tag + '.log'); serial.unlink(missing_ok=True); cpu, memory, _ = CASES[tag]
    return serial, [str(QEMU), '-cpu', cpu, '-m', str(memory), '-display', 'none', '-vga', 'none', '-device', 'virtio-vga', '-serial', f'file:{serial}', '-no-reboot', *options]


def self_test(tag, disk):
    """Boot from the floppy image; the kernel tests itself and ends the machine with an exit code."""
    serial, args = machine(tag, '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on', '-boot', 'a', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4')
    expected = CASES[tag][2]
    if tag == 'smp':
        args += ['-smp', '4']
    if tag == 'ahci':
        args += ['-machine', 'q35', '-drive', f'if=none,id=d0,file={disk},format=raw', '-device', 'ahci,id=ahci', '-device', 'ide-hd,drive=d0,bus=ahci.0']
    elif tag == 'nvme':
        args += ['-machine', 'q35', '-drive', f'if=none,id=n0,file={disk},format=raw', '-device', 'nvme,serial=nx0,drive=n0']
    elif disk:
        args += ['-drive', f'file={disk},format=raw,if=ide']
    if tag == 'ethernet':
        args += ['-netdev', 'user,id=network', '-device', 'rtl8139,netdev=network']
    if tag == 'usbnet':
        # Full self-tests with an Intel NIC (e1000e), an xHCI controller, USB HID devices and a hub attached: boot-time
        # enumeration happens before the memory baseline, and shared PCI interrupt lines must not disturb the tests.
        args += ['-smp', '2', '-netdev', 'user,id=network', '-device', 'e1000e,netdev=network', '-device', 'qemu-xhci,id=xhci',
                 '-device', 'usb-kbd,bus=xhci.0', '-device', 'usb-tablet,bus=xhci.0', '-device', 'usb-hub,bus=xhci.0,port=3', '-device', 'usb-mouse,bus=xhci.0,port=3.1']
    proc = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        output = proc.communicate(timeout=LIMIT)[0]
    except subprocess.TimeoutExpired:
        proc.kill(); output = proc.communicate()[0]
        raise AssertionError(f'{tag}: boot timed out\n{serial.read_text(errors="replace")}\n{output!r}') from None
    log = serial.read_text(errors='replace')
    assert proc.returncode == expected, (tag, proc.returncode, output, log)
    if expected == 35:
        assert '[64] UNSUPPORTED CPU:' in log and '[64] ALL TESTS PASSED' not in log, log
        return
    check_log(log, disk=bool(disk))
    if tag == 'ahci': assert '[64] ROOT sata0p1 (MBR FAT32, FAT32) on AHCI' in log and '[64] BLOCK SELFTEST sata0 PASS' in log, log
    if tag == 'nvme': assert '[64] ROOT nvme0n1p1 (MBR FAT32, FAT32) on NVMe' in log and '[64] BLOCK SELFTEST nvme0n1 PASS' in log, log
    if tag == 'no_entropy':   # no RDRAND/RDSEED: the kernel CRNG (random.c) is seeded by CPU jitter, dynamic ELF runs
        assert 'RANDOM cpu rdrand=no rdseed=no' in log and 'crng init done source=jitter' in log and '[64] DYNAMIC ALL PASSED' in log, log
    if tag == 'smp':
        assert '[64] SMP: 4 CPUs online' in log, log
        switches = [line for line in log.splitlines() if line.startswith('[64] SMP switches')][-1]
        assert switches.count('=0x') == 4 and '=0x0000000000000000' not in switches, switches
        assert '[64] TSC: synchronized' in log and ' warps 0/' in log, 'APs measured against the BSP TSC, no warps'
    if tag == 'ethernet':
        assert 'RTL8139 native DMA/IRQ ready' in log, log
        assert '[64] DHCP lease 10.0.2.15/24 gateway 10.0.2.2 dns 10.0.2.3' in log, 'kernel DHCP client bound to QEMU user networking'
    if tag == 'usbnet':
        assert 'Intel 82574L (e1000e) native DMA/IRQ ready' in log and '[64] USB boot enumeration complete, devices=4' in log, log
        assert 'keyboard ready (boot protocol)' in log and 'absolute pointer ready' in log and 'relative pointer ready' in log, log


def iso(tag, disk):
    """Exercise the ISO boot path and keep a picture of its final rendered screen."""
    control=qmp_local.QmpMonitor(WORK)
    serial, args = machine(tag, '-cdrom', str(OUT / 'nexus64.iso'), '-drive', f'file={disk},format=raw,if=ide', '-boot', 'd', '-qmp', control.argument, '-no-shutdown')
    proc = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        deadline = time.monotonic() + LIMIT
        while time.monotonic() < deadline:
            if serial.exists() and '[64] ALL TESTS PASSED' in serial.read_text(errors='replace'): break
            if proc.poll() is not None: raise AssertionError(proc.communicate()[0])
            time.sleep(.2)
        check_log(serial.read_text(errors='replace'), disk=True)
        with control.open() as monitor:
            qmp=monitor.command
            ppm = WORK / 'native64.ppm'
            qmp('screendump', {'filename': str(ppm)})
            Image.open(ppm).save(WORK / 'native64.png')
            qmp('quit')
        proc.wait(timeout=60)
    finally:
        if proc.poll() is None: proc.kill(); proc.wait()
        control.cleanup(proc)


def run(tag):
    """One configuration from its disk copy to its checks; True when it passed."""
    disk = None if tag in NO_DISK else WORK / (tag + '-disk.img')
    try:
        if disk: shutil.copyfile(OUT / 'apps64.img', disk)
        (iso if tag == 'iso' else self_test)(tag, disk)
        if disk: assert hashlib.sha256(disk.read_bytes()).digest() == disk_hash, 'the read-only loader wrote to its test disk'
        text = 'PASS ' + tag
    except Exception:   # noqa: BLE001 - whatever went wrong belongs to this configuration; the others still run
        text = f'FAIL {tag}\n{traceback.format_exc()}'
    finally:
        if disk: disk.unlink(missing_ok=True)
    if not (text == 'PASS iso' and len(names) == len(CASES)): sys.stdout.write(text + '\n'); sys.stdout.flush()   # (a full run ends with the line for the ISO)
    return text.startswith('PASS')


disk_hash = hashlib.sha256((OUT / 'apps64.img').read_bytes()).digest()
shared = [name for name in names if name != 'smp']   # four CPUs share the PC with nobody
with ThreadPoolExecutor(max(1, options.jobs)) as pool: results = dict(zip(shared, pool.map(run, shared)))
if 'smp' in names: results['smp'] = run('smp')
if hashlib.sha256((OUT / 'apps64.img').read_bytes()).digest() != disk_hash: raise SystemExit('FAIL a VM modified the application disk')
failed = [name for name in names if not results[name]]
if failed: raise SystemExit('FAIL native x86-64 campaign: ' + ', '.join(failed))
if len(names) == len(CASES): print('PASS ISO boot and screenshot; native x86-64 campaign complete', flush=True)
else: print(f'PASS {len(names)} of {len(CASES)} configurations; the others were not chosen', flush=True)
