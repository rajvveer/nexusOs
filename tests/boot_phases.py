"""Firmware -> /sbin/init boot time, by phase, with the desktop launcher's machine (build.py desktop_machine_options:
q35, NVMe root, e1000e, xHCI keyboard + tablet, virtio-vga, AC97, 4 CPUs, 2 GiB, WHPX) and host-side timestamps of
every serial line (QEMU -serial stdio, read through a pipe) and of SeaBIOS's debug console.

    python -I tests/boot_phases.py DISK WORK [--uefi] [--runs N] [--tcg] [--cmdline "..."] [--smp N] [--json OUT]

DISK: a desktop disk (raw or qcow2; attached through a fresh qcow2 overlay in WORK, never written). The run stops at
"[64] LOADING /sbin/init" (or a slot's init). Phases (seconds, median over the runs):
  firmware   QEMU start -> the loader's first line (UEFI: "NexusOS UEFI loader"; BIOS: SeaBIOS "Booting from")
  loader     -> the kernel's first line (BIOS: stage 2 reads kernel.bin + zboot unpacks it; UEFI: BOOTX64.EFI)
  early      -> "[64] E820 managed" (boot info, CPU tables, ACPI tables, page tables, physical memory)
  selftests  -> "Calibrated TSC" (the boot self-tests of memory, address spaces, descriptors, signals, credentials, PID)
  acpi_aml   -> "[64] ACPI AML ready" (uACPI namespace)
  platform   -> "PCI:" (SMP start, input, vDSO, caches)
  devices    -> "[64] block devices" / root found (network, sound, GPU, DRM, power, NVMe/AHCI probing)
  usb        -> the USB enumeration line
  root       -> the root mount ("native ATA/... mount")
  init       -> "[64] LOADING /sbin/init"
Prints a table and every phase's last serial line, so a phase's boundaries can be checked against the log.
"""
from pathlib import Path
import argparse
import importlib.util
import json
import re
import statistics
import subprocess
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
QEMU_IMG = r'C:\Program Files\qemu\qemu-img.exe'
spec = importlib.util.spec_from_file_location('bp_build', ROOT / 'arch/x86_64/build.py')
build = importlib.util.module_from_spec(spec); spec.loader.exec_module(build)

PHASES = [('firmware', r'NexusOS UEFI loader|Booting from (Floppy|Hard Disk)'), ('loader', r'NexusOS native x86-64'),
          ('early', r'\[64\] E820 managed'), ('selftests', r'\[64\] Calibrated TSC'), ('acpi_aml', r'\[64\] ACPI AML ready'),
          ('platform', r'PCI: \d+ devices found'), ('devices', r'\[64\] (NVMe|BLOCK|block|AHCI).*?(root|nvme0n1)'),
          ('usb', r'USB boot enumeration complete|absolute pointer ready'), ('root', r'native ATA/(FAT32|ext4) (root )?mount'),
          ('init', r'\[64\] LOADING (/sbin/init|/boot/nexus/slot-./init)')]


def boot(disk, work, run, uefi, tcg, cmdline, smp, port=9201):
    overlay = work / f'overlay-{run}.qcow2'; overlay.unlink(missing_ok=True)
    fmt = 'qcow2' if str(disk).endswith('.qcow2') else 'raw'
    subprocess.run([QEMU_IMG, 'create', '-q', '-f', 'qcow2', '-b', str(disk), '-F', fmt, str(overlay)], check=True)
    machine = build.desktop_machine_options(overlay, uefi=uefi)
    machine = [str(m).replace(f'file={overlay},format=raw', f'file={overlay},format=qcow2') for m in machine]
    machine = [m if m != 'sdl' else 'none' for m in machine]   # no window on the user's desktop
    debugcon = work / f'seabios-{run}.log'
    command = [QEMU, *build.desktop_cpu_options(tcg), '-smp', str(smp), '-m', '2048', *machine,
               '-audiodev', 'none,id=snd0', '-device', 'AC97,audiodev=snd0', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4',
               '-serial', 'stdio', '-no-reboot']
    if not uefi: command += ['-chardev', f'socket,id=dbg,host=127.0.0.1,port={port},server=on,wait=on', '-device', 'isa-debugcon,iobase=0x402,chardev=dbg']
    if cmdline: command += ['-fw_cfg', 'name=opt/nexus/cmdline,string=' + cmdline]
    lines, done = [], threading.Event()
    start = time.perf_counter()
    proc = subprocess.Popen([str(c) for c in command], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    build.unthrottle(proc.pid)

    def reader(stream, prefix):
        pending = b''
        while True:
            chunk = stream.read1(65536)
            if not chunk: return
            now = time.perf_counter() - start; pending += chunk
            while b'\n' in pending:
                line, pending = pending.split(b'\n', 1)
                lines.append((now, prefix + line.decode('latin1').rstrip('\r')))
                if re.search(PHASES[-1][1], lines[-1][1]): done.set()
    threading.Thread(target=reader, args=(proc.stdout, ''), daemon=True).start()
    if not uefi:   # SeaBIOS debug console (TCP; QEMU waits for this connection before the guest starts)
        def bios():
            import socket
            for _ in range(500):
                try: sock = socket.create_connection(('127.0.0.1', port), timeout=1); break
                except OSError: time.sleep(0.01)
            else: return
            sock.settimeout(None); pending = b''
            while True:
                try: chunk = sock.recv(4096)
                except OSError: return
                if not chunk: return
                now = time.perf_counter() - start; pending += chunk
                while b'\n' in pending:
                    line, pending = pending.split(b'\n', 1); lines.append((now, '[bios] ' + line.decode('latin1').rstrip('\r')))
        threading.Thread(target=bios, daemon=True).start()
    done.wait(180)
    proc.kill(); proc.wait()
    time.sleep(0.3)
    overlay.unlink(missing_ok=True); debugcon.unlink(missing_ok=True)
    lines.sort(key=lambda x: x[0])
    (work / f'boot-{run}.log').write_text(''.join(f'{t:8.3f} {l}\n' for t, l in lines))
    marks, last = {}, 0.0
    for name, pattern in PHASES:
        hit = next((t for t, l in lines if t >= last and re.search(pattern, l)), None)
        if hit is not None: marks[name] = hit; last = hit
    return marks


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('disk', type=Path); ap.add_argument('work', type=Path)
    ap.add_argument('--uefi', action='store_true'); ap.add_argument('--tcg', action='store_true')
    ap.add_argument('--runs', type=int, default=3); ap.add_argument('--cmdline', default='')
    ap.add_argument('--smp', type=int, default=build.desktop_cpu_count()); ap.add_argument('--json', type=Path)
    a = ap.parse_args()
    a.work.mkdir(parents=True, exist_ok=True)
    runs = [boot(a.disk, a.work, i, a.uefi, a.tcg, a.cmdline, a.smp) for i in range(a.runs)]
    names = [n for n, _ in PHASES]
    table = {}
    print(f'{"phase":10s} ' + ' '.join(f'run{i:<5d}' for i in range(len(runs))) + '  median(s)  cumulative')
    for i, name in enumerate(names):
        durations = []
        for r in runs:
            if name not in r: durations.append(None); continue
            previous = max([r[n] for n in names[:i] if n in r] or [0.0])
            durations.append(r[name] - previous)
        valid = [d for d in durations if d is not None]
        median = statistics.median(valid) if valid else None
        cumulative = statistics.median([r[name] for r in runs if name in r]) if valid else None
        table[name] = {'median': median, 'cumulative': cumulative, 'runs': durations}
        print(f'{name:10s} ' + ' '.join(f'{d:8.3f}' if d is not None else '     -  ' for d in durations) +
              (f'  {median:8.3f}  {cumulative:8.3f}' if valid else '  (not seen)'))
    if a.json: a.json.write_text(json.dumps({'machine': 'uefi' if a.uefi else 'bios', 'accel': 'tcg' if a.tcg else 'whpx', 'phases': table}, indent=1))
    return 0


if __name__ == '__main__':
    sys.exit(main())
