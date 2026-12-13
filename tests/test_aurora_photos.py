"""python -I tests/test_aurora_photos.py. Requires Pillow, the built boot image and Chrome runtime."""
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
ARCH = ROOT / 'arch/x86_64'
OUT = ARCH / 'out'
LIB = 'lib/x86_64-linux-gnu/'
RUNTIME = OUT / 'chrome-root/usr' / LIB
sys.path.insert(0, str(ROOT / 'userland'))
import ext4lib
import fatput


def fixtures(work, binary):
    yield binary, 'sbin/init'
    yield RUNTIME / 'ld-linux-x86-64.so.2', 'lib64/ld-linux-x86-64.so.2'
    for name in ('libc.so.6', 'libm.so.6', 'libglib-2.0.so.0', 'libgobject-2.0.so.0', 'libgmodule-2.0.so.0',
                 'libgio-2.0.so.0', 'libpng16.so.16', 'libjpeg.so.62', 'libgdk_pixbuf-2.0.so.0', 'libz.so.1',
                 'libmount.so.1', 'libselinux.so.1', 'libblkid.so.1', 'libatomic.so.1', 'libpcre2-8.so.0',
                 'libffi.so.8'):
        path = RUNTIME / name
        yield path if path.is_file() else next(RUNTIME.glob(name + '.*')), LIB + name

    colors = Image.new('RGBA', (800, 400))
    colors.paste((255, 0, 0), (0, 0, 400, 200))
    colors.paste((0, 255, 0), (400, 0, 800, 200))
    colors.paste((0, 0, 255), (400, 200, 800, 400))
    colors.save(work / '01.png')
    exif = Image.Exif()
    exif[274] = 6
    Image.new('RGB', (48, 32), 'red').save(work / '02.jpg', exif=exif)
    Image.new('RGB', (5, 4), (16, 48, 80)).save(work / '03.bmp')
    for name in ('01.png', '02.jpg', '03.bmp'):
        yield work / name, 'pictures/' + name
    png = bytearray((work / '01.png').read_bytes())
    bmp = bytearray((work / '03.bmp').read_bytes())
    struct.pack_into('<I', bmp, 18, 1 << 30)
    struct.pack_into('>I', png, 16, 20000)
    struct.pack_into('>I', png, 29, zlib.crc32(png[12:29]))
    for name, data in [('truncated.png', png[:19]), ('oversize.bmp', bmp), ('oversize.png', png)]:
        (work / name).write_bytes(data)
        yield work / name, 'bad/' + name


def boot(work, files, kind):
    disk = work / (kind + '.img')
    log = work / (kind + '.log')
    if kind == 'ext4':
        ext4lib.mkfs(str(disk), size_bytes=64 << 20)
        fs = ext4lib.Writer(str(disk))
        try:
            for src, dest in files:
                fs.put_file(str(src), '/' + dest, mode=0o755)
            fs.ensure_dir(['empty'])
            fs.ensure_dir(['tmp'], mode=0o1777)
        finally:
            fs.close()
    else:
        with disk.open('xb') as f:
            f.truncate(64 << 20)
        fs = fatput.Fat32(str(disk), create=True)
        fs.base, fs.limit = 16 << 20, 48 << 20
        fs.format(fs.limit // 512)
        fs.close()
        mbr = bytearray(512)
        mbr[450] = 0x0c
        struct.pack_into('<II', mbr, 454, 32768, 98304)
        mbr[510:] = b'\x55\xaa'
        with disk.open('r+b') as f:
            f.write(mbr)
        fs = fatput.Fat32(str(disk))
        try:
            for src, dest in files:
                fs.put(str(src), dest)
            fs.mkdir('empty')
            fs.mkdir('tmp')
        finally:
            fs.close()
    qemu = shutil.which('qemu-system-x86_64') or r'C:\Program Files\qemu\qemu-system-x86_64.exe'
    p = subprocess.run([qemu, '-cpu', 'max', '-m', '256', '-net', 'none',
                        '-drive', f'file={work / "kernel.img"},format=raw,if=floppy,readonly=on',
                        '-drive', f'file={disk},format=raw,if=ide', '-boot', 'a', '-display', 'none',
                        '-vga', 'none', '-device', 'virtio-vga', '-serial', f'file:{log}',
                        '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4'], timeout=60)
    output = log.read_text(errors='replace')
    if p.returncode != 33 or 'AURORA PHOTOS TEST PASSED' not in output or 'INIT SESSION RETURNED' not in output:
        raise AssertionError(output[-2800:])
    print(kind, 'Aurora Photos tests passed')


def main():
    with tempfile.TemporaryDirectory(prefix='photos-') as temp:
        work = Path(temp)
        zig = shutil.which('zig') or str(ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe')
        binary = work / 'photos.elf'
        subprocess.run([zig, 'cc', '-target', 'x86_64-linux-gnu.2.41', '-DNEXUS_HOSTED=1', '-DNEXUS_AURORA=1',
                        '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', '-Wall', '-Wextra', '-Werror',
                        '-O2', '-fPIE', '-pie', str(ROOT / 'tests/aurora_photos_test.c'),
                        str(ARCH / 'aurora_graphics.c'), '-o', str(binary)], check=True)
        shutil.copyfile(OUT / 'nexus64.img', work / 'kernel.img')
        files = list(fixtures(work, binary))
        for kind in ('fat', 'ext4'):
            boot(work, files, kind)


if __name__ == '__main__':
    main()
