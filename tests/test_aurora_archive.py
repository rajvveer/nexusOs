"""python -I tests/test_aurora_archive.py

Run Aurora's file, save, dispatch and archive tests as /sbin/init on freshly formatted offline FAT32
and ext4 fixtures. Requires the built kernel and unpacked browser runtime.
"""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
RUNTIME = OUT / 'chrome-root/usr/lib/x86_64-linux-gnu'
sys.path.insert(0, str(ROOT / 'userland'))
import ext4lib
import fatput


def run_case(work, binary, kind):
    disk = work / (kind + '.img')
    serial = work / (kind + '.log')
    files = [(binary, 'sbin/init'),
             (RUNTIME / 'ld-linux-x86-64.so.2', 'lib64/ld-linux-x86-64.so.2'),
             (RUNTIME / 'libc.so.6', 'lib/x86_64-linux-gnu/libc.so.6'),
             (next(RUNTIME.glob('libz.so.1.*')), 'lib/x86_64-linux-gnu/libz.so.1')]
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
    if (proc.returncode != 33 or any(mark not in log for mark in (
            'AURORA NAMESPACE TEST PASSED', 'AURORA FILES TEST PASSED', 'AURORA ARCHIVE TEST PASSED', 'AURORA BACKEND TEST PASSED')) or 'INIT SESSION RETURNED' not in log
            or 'KERNEL_FAULT' in log or 'USER_FAULT' in log):
        raise AssertionError(log[-3500:])
    print(f'{kind} files, archive and backend tests passed')


def main():
    with tempfile.TemporaryDirectory(prefix='aurora-archives-') as tmp:
        work = Path(tmp)
        binary = work / 'archive.elf'
        zig = shutil.which('zig') or str(ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe')
        subprocess.run([zig, 'cc', '-target', 'x86_64-linux-gnu.2.41', '-DNEXUS_HOSTED=1', '-DNEXUS_AURORA=1',
                        '-ffunction-sections',
                        '-fdata-sections', '-Wl,--gc-sections', '-Wall', '-Wextra', '-Werror', '-O2', '-fPIE', '-pie',
                        '-x', 'c', str(ROOT / 'tests/aurora_extra_test.c'), '-o', str(binary)], check=True)
        shutil.copyfile(OUT / 'nexus64.img', work / 'kernel.img')
        for kind in ('fat', 'ext4'):
            run_case(work, binary, kind)


if __name__ == '__main__':
    main()
