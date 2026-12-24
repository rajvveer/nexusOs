"""Build one hosted C test and run it as /sbin/init of a small disposable guest (FAT32 or ext4).

Shared by the tests of the built-in Aurora applications. The drawing toolkit and the modules that several applications
share are linked in; the application under test is #included by its test (tests/aurora_app_host.h).
Needs the built boot image (python arch/x86_64/build.py build) and the glibc runtime under arch/x86_64/out."""
from pathlib import Path
import importlib.util
import shutil
import struct
import subprocess
import sys

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
ARCH = ROOT / 'arch/x86_64'
OUT = ARCH / 'out'
LIB = 'lib/x86_64-linux-gnu/'
RUNTIME = OUT / 'chrome-root/usr' / LIB
SHARED = ('aurora_ui', 'aurora_text', 'aurora_graphics', 'aurora_filekit', 'aurora_places', 'aurora_pictures',
          'aurora_area', 'aurora_vt', 'aurora_a11y_client')
LEGACY = ('macui', 'gui', 'font', 'gfx', 'theme', 'appui', 'crypto')
sys.path.insert(0, str(ROOT / 'userland'))
import ext4lib
import fatput


def zig():
    return shutil.which('zig') or str(ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe')


def text_flags():
    spec = importlib.util.spec_from_file_location('guest_desktop', ARCH / 'desktop.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.text_flags()


def build(test, binary, apps=True, flags=()):
    """apps: the test needs the toolkit and the shared modules of the applications."""
    sdk = OUT / 'desktop-sdk'
    command = [zig(), 'cc', '-target', 'x86_64-linux-gnu.2.41', '-DNEXUS_HOSTED=1', '-DNEXUS_AURORA=1', '-O2', '-fPIE', '-pie',
               '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', '-Wall', '-Wextra', '-Werror',
               '-Wno-unused-function', *flags]
    if apps:
        command += ['-I', sdk / 'usr/include', '-I', sdk, *text_flags(), *[ARCH / (name + '.c') for name in SHARED],
                    *[ROOT / 'kernel' / (name + '.c') for name in LEGACY], RUNTIME / 'libxkbcommon.so.0.0.0', '-lm']
    subprocess.run([str(part) for part in [*command, '-x', 'c', test, '-x', 'none', '-o', binary]], check=True)


def runtime(*names):
    """The dynamic loader and the libraries as (host file, guest path)."""
    yield RUNTIME / 'ld-linux-x86-64.so.2', 'lib64/ld-linux-x86-64.so.2'
    for name in ('libc.so.6', 'libm.so.6', *names):
        path = RUNTIME / name
        yield path if path.is_file() else next(RUNTIME.glob(name + '.*')), LIB + name


def make_disk(disk, kind, files, folders=(), megabytes=64):
    if kind == 'ext4':
        ext4lib.mkfs(str(disk), size_bytes=megabytes << 20)
        fs = ext4lib.Writer(str(disk))
        try:
            for source, target in files:
                fs.put_file(str(source), '/' + target, mode=0o755)
            for folder in folders:
                fs.ensure_dir(folder.split('/'))
            fs.ensure_dir(['tmp'], mode=0o1777)
        finally:
            fs.close()
        return
    with disk.open('xb') as f:
        f.truncate(megabytes << 20)
    if megabytes > 64:      # a volume without a partition is only 10 MiB
        fs = fatput.Fat32(str(disk), create=True)
        fs.base, fs.limit = 16 << 20, (megabytes - 16) << 20
        fs.format(fs.limit // 512)
        fs.close()
        mbr = bytearray(512)
        mbr[450] = 0x0c
        struct.pack_into('<II', mbr, 454, 32768, (megabytes - 16) * 2048)
        mbr[510:] = b'\x55\xaa'
        with disk.open('r+b') as f:
            f.write(mbr)
    fs = fatput.Fat32(str(disk), create=True)
    try:
        for source, target in files:
            fs.put(str(source), target)
        for folder in (*folders, 'tmp'):
            fs.mkdir(folder)
    finally:
        fs.close()


def boot(work, kind, files, passed, folders=(), memory=256, megabytes=64, timeout=60):
    """Runs files' sbin/init; the guest must print `passed` and end by itself. Returns the serial log."""
    disk, log, kernel = work / (kind + '.img'), work / (kind + '.log'), work / (kind + '-kernel.img')
    make_disk(disk, kind, files, folders, megabytes)
    shutil.copyfile(OUT / 'nexus64.img', kernel)
    qemu = shutil.which('qemu-system-x86_64') or r'C:\Program Files\qemu\qemu-system-x86_64.exe'
    result = subprocess.run([qemu, '-cpu', 'max', '-m', str(memory), '-net', 'none',
                             '-drive', f'file={kernel},format=raw,if=floppy,readonly=on',
                             '-drive', f'file={disk},format=raw,if=ide', '-boot', 'a', '-display', 'none',
                             '-vga', 'none', '-device', 'virtio-vga', '-serial', f'file:{log}',
                             '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4'], timeout=timeout)
    output = log.read_text(errors='replace')
    if (result.returncode != 33 or passed not in output or 'INIT SESSION RETURNED' not in output
            or 'KERNEL_FAULT' in output or 'USER_FAULT' in output):
        raise AssertionError(output[-3500:])
    return output
