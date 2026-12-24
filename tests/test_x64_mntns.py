"""Mount namespace campaign: /bin/mntns64 (arch/x86_64/mntns_user.c) as root under the kernel campaign /nexus/test-mntns:
tmpfs (files, links, nodes, rename flags, xattrs, size/nr_inodes limits, remount, busy/detach), CLONE_NEWNS isolation,
setns, UTS namespaces, a runc-style container root (proc, read-only /proc/sys, sysfs, cgroup2, tmpfs /dev with a
/dev/null bind, devpts, pivot_root . ., exec inside), the bubblewrap sequence, unprivileged user-namespace mounts
(nodev, MNT_LOCKED, proc ownership), propagation flags, hostile arguments, mounts over the kernel's own /proc, /sys and
/etc/resolv.conf, and Android's container sequence (chroot, shared "/", slave copies, vold's later mounts); then every
page must be reclaimed.
Usage: python -I tests/test_x64_mntns.py [WORKDIR] [--smp 1,2]"""
from pathlib import Path
import argparse, importlib.util, shutil, subprocess, sys, time
sys.path.insert(0, str(Path(__file__).resolve().parent)); import nexus_paths  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
parser = argparse.ArgumentParser()
parser.add_argument('work', nargs='?')
parser.add_argument('--smp', default='1,2')
options = parser.parse_args()
smps = [int(x) for x in options.smp.split(',')]
WORK = Path(options.work) if options.work else nexus_paths.runs('native64-mntns')
WORK.mkdir(parents=True, exist_ok=True)
fatput = importlib.util.module_from_spec(importlib.util.spec_from_file_location('fatput', ROOT / 'userland/fatput.py'))
importlib.util.spec_from_file_location('fatput', ROOT / 'userland/fatput.py').loader.exec_module(fatput)

EXPECT = ['[64] MNTNS PASS: tmpfs', '[64] MNTNS PASS: CLONE_NEWNS', '[64] MNTNS PASS: runc-style', '[64] MNTNS PASS: bubblewrap',
          '[64] MNTNS PASS: unprivileged', '[64] MNTNS PASS: binds', '[64] MNTNS PASS: programs', '[64] MNTNS PASS: mounts over', "[64] MNTNS PASS: Android's container", '[64] MNTNS ALL PASSED', '[64] MNTNS CAMPAIGN PASSED']
for smp in smps:
    tag = f'smp{smp}'
    disk = WORK / (tag + '-disk.img'); shutil.copyfile(OUT / 'apps64.img', disk)
    marker = WORK / 'marker'; marker.write_bytes(b'1')
    fatput.main(['fatput', str(disk), 'put', str(marker), 'nexus/test-mntns', 'mkdir', 'var', 'mkdir', 'var/lib', 'mkdir', 'var/lib/nexus',
                 'put', str(marker), 'var/lib/nexus/secret'])   # root's private folder: what unprivileged binds and overlays must not open
    serial = WORK / (tag + '.log'); serial.unlink(missing_ok=True)
    command = [QEMU, '-cpu', 'max', '-m', '512', '-smp', str(smp),
               '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on',
               '-drive', f'file={disk},format=raw,if=ide',
               '-boot', 'a', '-display', 'none', '-vga', 'none', '-device', 'virtio-vga',
               '-netdev', 'user,id=n0', '-device', 'e1000,netdev=n0',
               '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
    started = time.monotonic()
    p = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        out = p.communicate(timeout=420)[0]
    except subprocess.TimeoutExpired:
        p.kill(); out = p.communicate()[0]
        disk.unlink(missing_ok=True)
        raise AssertionError(f'{tag}: timed out\n' + serial.read_text(errors="replace")[-4000:])
    log = serial.read_text(errors='replace'); disk.unlink(missing_ok=True); marker.unlink(missing_ok=True)
    for line in log.splitlines():
        if 'MNTNS' in line or 'MOUNT' in line or 'FAIL' in line or 'FAULT' in line or 'OOM' in line: print(' ', line)
    assert p.returncode == 33, (tag, p.returncode, out, log[-4000:])
    for bad in ('[64] FAIL', 'KERNEL_FAULT', 'MNTNS FAIL', 'USER_FAULT'):
        assert bad not in log, (tag, bad, log[-4000:])
    for t in EXPECT:
        assert t in log, (tag, 'missing: ' + t, log[-4000:])
    print(f'PASS {tag} (smp={smp}) in {time.monotonic() - started:.1f} s', flush=True)
print('PASS mount namespace campaign: tmpfs, namespaces, container roots, unprivileged rules')
