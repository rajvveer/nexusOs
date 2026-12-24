"""python -I tests/test_aurora_photos.py. Requires Pillow, the built boot image and Chrome runtime."""
from pathlib import Path
import struct
import sys
import tempfile
import zlib
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))
import aurora_guest


def fixtures(work, binary):
    yield binary, 'sbin/init'
    yield from aurora_guest.runtime('libxkbcommon.so.0', 'libglib-2.0.so.0', 'libgobject-2.0.so.0', 'libgmodule-2.0.so.0',
                                    'libgio-2.0.so.0', 'libpng16.so.16', 'libjpeg.so.62', 'libgdk_pixbuf-2.0.so.0',
                                    'libz.so.1', 'libmount.so.1', 'libselinux.so.1', 'libblkid.so.1', 'libatomic.so.1',
                                    'libpcre2-8.so.0', 'libffi.so.8')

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
    struct.pack_into('>I', png, 16, 40000)
    struct.pack_into('>I', png, 29, zlib.crc32(png[12:29]))
    for name, data in [('truncated.png', png[:19]), ('oversize.bmp', bmp), ('oversize.png', png)]:
        (work / name).write_bytes(data)
        yield work / name, 'bad/' + name


def main():
    with tempfile.TemporaryDirectory(prefix='photos-') as temp:
        work = Path(temp)
        binary = work / 'photos.elf'
        aurora_guest.build(aurora_guest.ROOT / 'tests/aurora_photos_test.c', binary)
        files = list(fixtures(work, binary))
        for kind in ('fat', 'ext4'):
            aurora_guest.boot(work, kind, files, 'AURORA PHOTOS TEST PASSED', folders=['empty'], memory=512, megabytes=128)
            print(kind, 'Aurora Photos tests passed')


if __name__ == '__main__':
    main()
