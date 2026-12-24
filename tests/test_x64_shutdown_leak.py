"""pid 1's exit at power-off: the filesystems are synced and unmounted BEFORE the kernel's ownership-leak verdict
(integ3 merge fix (13), wave 3). Before it, a leak found when pid 1 exited panicked first, and an ext4 root lost the
writes still in the cache (test_x64_update_sb: nexus-update's A/B slot vanished).

python -I tests/test_x64_shutdown_leak.py [WORK] [--accel tcg|whpx]

A copy of out/apps64-ext4.img gets /sbin/init = a small static program (built here with the tree's zig, musl) that
writes 4 MiB to /home/nexus/leak-test.dat without fsync and exits 0, /nexus/init-as-root and /nexus/crash (the crash
log), and boots twice:
  clean   no leak: "[64] SHUTDOWN filesystems synced and unmounted", no FAIL line, exit 33 (power-off), the file is
          complete on the host and the volume is clean (no journal recovery, valid state)
  leak    /nexus/test-shutdown-leak makes the init session leak one page on purpose: the release kernel shows the order
          INIT SESSION RETURNED -> SHUTDOWN filesystems synced and unmounted -> FAIL: process allocation ownership leak
          (1 page) -> CRASHLOG panic record written to disk -> power-off (exit 33); the 4 MiB file is complete and the
          volume clean (no data loss), and /nexus/crash/pstore.bin holds the record ("process allocation ownership
          leak") that the next boot archives for nexus-bugreport.
"""
from pathlib import Path
import argparse
import importlib.util
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
sys.path.insert(0, str(ROOT / 'tests')); import nexus_paths  # noqa: E402
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
ZIG = ROOT / 'tools' / 'zig-x86_64-windows-0.15.2' / 'zig.exe'
ap = argparse.ArgumentParser()
ap.add_argument('work', nargs='?', type=Path, default=nexus_paths.runs('native64-shutdown-leak'))
ap.add_argument('--accel', default='tcg', choices=['tcg', 'whpx'])
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
ACCEL = {'tcg': ['-cpu', 'max'], 'whpx': ['-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+rdrand,+ssse3,+sse4.1,+sse4.2,+popcnt']}


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


ext4lib = module('ext4lib', ROOT / 'userland/ext4lib.py')
INIT_C = r'''
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
int main(void) {
    static char block[65536];
    for (unsigned i = 0; i < sizeof(block); i++) block[i] = (char)(i * 131 + 7);
    int fd = open("/home/nexus/leak-test.dat", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) { printf("[64] LEAKTEST open failed\n"); return 1; }
    for (int k = 0; k < 64; k++) if (write(fd, block, sizeof(block)) != (ssize_t)sizeof(block)) { printf("[64] LEAKTEST write failed\n"); return 1; }
    close(fd);   /* no fsync: only the kernel's final sync puts this on the disk */
    printf("[64] LEAKTEST wrote 4 MiB without fsync, init exits\n"); fflush(stdout);
    return 0;
}
'''
BLOCK = bytes((i * 131 + 7) & 255 for i in range(65536))
checks = []


def check(name, ok, detail=''):
    checks.append(bool(ok)); print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[-1500:]), flush=True)


source = WORK / 'leak_init.c'; source.write_text(INIT_C)
init = WORK / 'leak_init.elf'
r = subprocess.run([str(ZIG), 'cc', '-target', 'x86_64-linux-musl', '-static', '-O2', '-s', str(source), '-o', str(init)], capture_output=True, text=True)
if r.returncode: raise SystemExit('cannot build the test init: ' + r.stderr[-2000:])


def prepare(tag, leak):
    disk = WORK / (tag + '.img'); disk.unlink(missing_ok=True); shutil.copyfile(OUT / 'apps64-ext4.img', disk)
    fs = ext4lib.Writer(str(disk))
    for path, data, mode in [('/sbin/init', init.read_bytes(), 0o755), ('/nexus/init-as-root', b'1', 0o644)] + \
                            ([('/nexus/test-shutdown-leak', b'1', 0o644)] if leak else []):
        fs.ensure_dir(fs.split(path)[:-1], 0o755, 0, 0); fs.put_bytes(data, path, mode, 0, 0)
    fs.ensure_dir(fs.split('/nexus/crash/x')[:-1], 0o700, 0, 0)   # opt in to the crash log (crashlog_boot)
    fs.close()
    return disk


def boot(disk, tag, timeout=420):
    serial = WORK / (tag + '.log'); serial.unlink(missing_ok=True)
    cmd = [QEMU, *ACCEL[args.accel], '-smp', '2', '-m', '512', '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on',
           '-drive', f'file={disk},format=raw,if=ide', '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
           '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
    t = time.time(); p = subprocess.run(cmd, timeout=timeout, capture_output=True)
    print(f'  {tag}: exit {p.returncode} in {time.time() - t:.0f}s', flush=True)
    return p.returncode, serial.read_text(encoding='latin1')


def host_view(disk):
    """(volume clean, journal replayed, leak-test.dat complete, pstore.bin bytes or None)"""
    c = ext4lib.Checker(str(disk)); errors = c.run()
    clean = not errors and not c.replayed and not (c.fs.sb.incompat & ext4lib.INCOMPAT_RECOVER) and bool(c.fs.sb.state & ext4lib.STATE_VALID)
    c.fs.close()
    fs = ext4lib.Ext4(str(disk))
    try:
        ino = fs.lookup('/home/nexus/leak-test.dat'); data = fs.read_file(fs.read_inode(ino)) if ino else b''
        pino = fs.lookup('/nexus/crash/pstore.bin'); pstore = fs.read_file(fs.read_inode(pino)) if pino else None
    finally:
        fs.close()
    return clean, errors[:5], data == BLOCK * 64, len(data), pstore


def order(log, markers):
    at = [log.find(m) for m in markers]
    return all(a >= 0 for a in at) and at == sorted(at), dict(zip(markers, at))


try:
    disk = prepare('clean', False); rc, log = boot(disk, 'clean')
    clean, errors, complete, size, _ = host_view(disk)
    check('clean: pid 1 wrote the file and exited; storage synced before the verdict', '[64] LEAKTEST wrote 4 MiB' in log and
          order(log, ['[64] INIT SESSION RETURNED', '[64] SHUTDOWN filesystems synced and unmounted'])[0], log[-2500:])
    check('clean: no leak report, power-off (exit 33)', rc == 33 and 'ownership leak' not in log and '[64] FAIL' not in log and 'KERNEL_FAULT' not in log, log[-2500:])
    check('clean: the 4 MiB written without fsync is complete on the disk', complete, size)
    check('clean: the ext4 volume is clean (no journal recovery needed, valid state)', clean, errors)
    disk.unlink()

    disk = prepare('leak', True); rc, log = boot(disk, 'leak')
    clean, errors, complete, size, pstore = host_view(disk)
    ok, where = order(log, ['[64] LEAKTEST wrote 4 MiB', '[64] INIT SESSION RETURNED', '[64] SHUTDOWN filesystems synced and unmounted',
                            '[64] FAIL: process allocation ownership leak (0x0000000000000001 pages', '[64] CRASHLOG panic record written to disk',
                            '[64] SHUTDOWN continues after the leak report'])
    check('leak: order sync -> leak report (1 page) -> crash record -> power-off', ok, where)
    check('leak: the release kernel powers off normally (exit 33, no halt), no kernel fault', rc == 33 and 'KERNEL_FAULT' not in log, (rc, log[-2000:]))
    check('leak: no data loss - the 4 MiB written without fsync is complete', complete, size)
    check('leak: the ext4 volume is clean after the leak report', clean, errors)
    check('leak: /nexus/crash/pstore.bin holds the record for the next boot (nexus-bugreport)',
          pstore is not None and pstore[:8] == b'NXPSTOR1' and b'process allocation ownership leak' in pstore, None if pstore is None else pstore[:64])
    disk.unlink()
finally:
    for f in WORK.glob('*.img'): f.unlink(missing_ok=True)
print('RESULT %s %d checks' % ('PASS' if all(checks) and checks else 'FAIL', len(checks)), flush=True)
sys.exit(0 if all(checks) and checks else 1)
