"""overlayfs campaign: /bin/overlay64 (arch/x86_64/overlay_user.c) as root under the kernel campaign /nexus/test-overlay,
on the FAT32 test disk (layers on a tmpfs, xattrs: trusted.overlay.opaque) and on the ext4 test disk (layers on the ext4
root itself, no xattrs there: the ".wh..wh..opq" marker): merged lookup/readdir, copy-up, whiteouts, rename, hard links,
xattrs, mount rules and hostile options, the new mount API, a container root (overlay of "/", pivot_root, exec), an
unprivileged user-namespace overlay; then every page must be reclaimed.
Usage: python -I tests/test_x64_overlay.py [WORKDIR] [--smp 1,2] [--disks fat,ext4]"""
from pathlib import Path
import argparse, importlib.util, shutil, subprocess, sys, time
sys.path.insert(0, str(Path(__file__).resolve().parent)); import nexus_paths  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
parser = argparse.ArgumentParser()
parser.add_argument('work', nargs='?')
parser.add_argument('--smp', default='1,2')
parser.add_argument('--disks', default='fat,ext4')
parser.add_argument('--keep-ext4', help='copy the last ext4 disk here (for tests/ext4_linux_validator.py)')
options = parser.parse_args()
smps = [int(x) for x in options.smp.split(',')]
WORK = Path(options.work) if options.work else nexus_paths.runs('native64-overlay')
WORK.mkdir(parents=True, exist_ok=True)


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


fatput = module('fatput', ROOT / 'userland/fatput.py')
ext4lib = module('overlay_ext4lib', ROOT / 'userland/ext4lib.py')
EXPECT = ['[64] OVL PASS: merged view', '[64] OVL PASS: copy-up', '[64] OVL PASS: removal', '[64] OVL PASS: creation',
          '[64] OVL PASS: rename', '[64] OVL PASS: hard links', '[64] OVL PASS: rules', '[64] OVL PASS: new mount API',
          '[64] OVL PASS: hard links, fifos, device nodes',
          '[64] OVL PASS: container root', '[64] OVL PASS: unprivileged', '[64] OVL PASS: runtime plumbing', '[64] OVL ALL PASSED', '[64] OVERLAY CAMPAIGN PASSED']
for kind in options.disks.split(','):
    for smp in smps:
        tag = f'{kind}-smp{smp}'
        disk = WORK / (tag + '-disk.img'); marker = WORK / 'marker'; marker.write_bytes(b'1')
        if kind == 'fat':
            shutil.copyfile(OUT / 'apps64.img', disk)
            fatput.main(['fatput', str(disk), 'put', str(marker), 'nexus/test-overlay'])
        else:
            shutil.copyfile(OUT / 'apps64-ext4.img', disk)
            w = ext4lib.Writer(str(disk)); w.put_file(str(marker), 'nexus/test-overlay', mode=0o644, uid=0, gid=0); w.close()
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
            out = p.communicate(timeout=600)[0]
        except subprocess.TimeoutExpired:
            p.kill(); out = p.communicate()[0]
            disk.unlink(missing_ok=True)
            raise AssertionError(f'{tag}: timed out\n' + serial.read_text(errors="replace")[-4000:])
        log = serial.read_text(errors='replace')
        if kind == 'ext4' and options.keep_ext4: shutil.copyfile(disk, options.keep_ext4)
        disk.unlink(missing_ok=True); marker.unlink(missing_ok=True)
        for line in log.splitlines():
            if 'OVL' in line or 'OVERLAY' in line or 'FAIL' in line or 'FAULT' in line: print(' ', line)
        assert p.returncode == 33, (tag, p.returncode, out, log[-4000:])
        for bad in ('[64] FAIL', 'KERNEL_FAULT', 'OVL FAIL', 'USER_FAULT'):
            assert bad not in log, (tag, bad, log[-4000:])
        for t in EXPECT:
            assert t in log, (tag, 'missing: ' + t, log[-4000:])
        print(f'PASS {tag} in {time.monotonic() - started:.1f} s', flush=True)
print('PASS overlayfs campaign: merged view, copy-up, whiteouts, rename, links, xattrs, rules, mount API, container root, user namespaces')
