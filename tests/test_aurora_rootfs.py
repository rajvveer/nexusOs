"""Boot an Alpine executable inside a native namespace on fresh test filesystems."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
RUNTIME = OUT / 'chrome-root/usr/lib/x86_64-linux-gnu'
sys.path.insert(0, str(ROOT / 'userland'))
import ext4lib
import fatput
import tarfile
sys.path.insert(0, str(ROOT / 'arch/x86_64'))
import nexus_engine


def run_case(work, binary, kind, demo=None):
    disk = work / (kind + '.img')
    serial = work / (kind + '.log')
    files = [(binary, 'sbin/init'),
             (RUNTIME / 'ld-linux-x86-64.so.2', 'lib64/ld-linux-x86-64.so.2'),
             (RUNTIME / 'libc.so.6', 'lib/x86_64-linux-gnu/libc.so.6')]
    box = work / 'busybox'
    if demo is None:
        with tarfile.open(nexus_engine.asset('busybox-static.apk'), ignore_zeros=True) as tar:
            box.write_bytes(tar.extractfile('bin/busybox.static').read())
    else:
        box.write_bytes(demo['bin/busybox'])
        for name in ('workspace/demo.sh', 'workspace/docs/info.txt'):
            source = work / Path(name).name
            source.write_bytes(demo[name])
            files.append((source, 'fixture/' + name))
    marker = work / 'marker'
    marker.write_bytes(b'ok')
    files.extend([(box, 'fixture/bin/busybox'), (marker, 'fixture/marker')])
    if kind == 'fat':
        with disk.open('xb') as f:
            f.truncate(64 << 20)
        fs = fatput.Fat32(str(disk), create=True)
        try:
            for src, dest in files:
                fs.put(str(src), dest)
            fs.mkdir('tmp')
            fs.mkdir('home/nexus')
        finally:
            fs.close()
    else:
        ext4lib.mkfs(str(disk), size_bytes=64 << 20)
        fs = ext4lib.Writer(str(disk))
        try:
            for src, dest in files:
                fs.put_file(str(src), '/' + dest, mode=0o755)
            fs.ensure_dir(['tmp'], mode=0o1777)
            fs.ensure_dir(['home', 'nexus'])
        finally:
            fs.close()
    qemu = shutil.which('qemu-system-x86_64') or r'C:\Program Files\qemu\qemu-system-x86_64.exe'
    proc = subprocess.run([qemu, '-cpu', 'max', '-m', '192', '-net', 'none',
                           '-drive', f'file={work / "kernel.img"},format=raw,if=floppy,readonly=on',
                           '-drive', f'file={disk},format=raw,if=ide', '-boot', 'a', '-display', 'none',
                           '-vga', 'none', '-device', 'virtio-vga', '-serial', f'file:{serial}',
                           '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4'], timeout=60)
    log = serial.read_text(errors='replace')
    if (proc.returncode != 33 or "AURORA ROOTFS PASSED" not in log
            or "INIT SESSION RETURNED" not in log or "KERNEL_FAULT" in log or "USER_FAULT" in log):
        raise AssertionError(log[-3500:])
    if demo is not None:
        assert 'Hello from NexusOS' in log
    print(f"{kind} native rootfs passed")


def main(demo=None):
    with tempfile.TemporaryDirectory(prefix='rootfs-') as tmp:
        work = Path(tmp)
        binary = work / 'rootfs.elf'
        zig = shutil.which('zig') or str(ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe')
        subprocess.run([zig, 'cc', '-target', 'x86_64-linux-gnu.2.41', '-DNEXUS_HOSTED=1', '-DNEXUS_AURORA=1',
                        *(['-DNEXUS_PROJECT_DEMO=1'] if demo is not None else []), '-ffunction-sections',
                        '-fdata-sections', '-Wl,--gc-sections', '-Wall', '-Wextra', '-Werror', '-O2', '-fPIE', '-pie',
                        '-x', 'c', str(ROOT / 'tests/aurora_rootfs_test.c'), '-o', str(binary)], check=True)
        shutil.copyfile(OUT / 'nexus64.img', work / 'kernel.img')
        for kind in ('fat', 'ext4'):
            run_case(work, binary, kind, demo)


if __name__ == '__main__':
    main()
