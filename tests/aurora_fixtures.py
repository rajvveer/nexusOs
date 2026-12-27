"""Test files for the Aurora default-application tests (desk3 round 2): pictures, PDF, sound, video, archives, text in
several encodings, and hostile variants of each. Everything is generated here (PIL for pictures; the rest by hand), so
no download is involved.
"""
import io
import math
import os
import random
import struct
import tarfile
import zipfile
import zlib

from PIL import Image


def png(w, h, color, alpha=None):
    im = Image.new('RGBA' if alpha is not None else 'RGB', (w, h), color + ((alpha,) if alpha is not None else ()))
    for y in range(h // 4, h // 2):   # a white band: the picture is not one flat colour
        for x in range(w // 4, w // 2):
            im.putpixel((x, y), (255, 255, 255, 255) if alpha is not None else (255, 255, 255))
    b = io.BytesIO(); im.save(b, 'PNG'); return b.getvalue()


def picture(fmt, w, h, color, **options):
    im = Image.new('RGB', (w, h), color); b = io.BytesIO(); im.save(b, fmt, **options); return b.getvalue()


def gif(w, h, colors):
    frames = [Image.new('P', (w, h)) for _ in colors]
    for f, c in zip(frames, colors): f.putpalette(list(c) + [0] * 765); f.paste(0, (0, 0, w, h))
    b = io.BytesIO(); frames[0].save(b, 'GIF', save_all=True, append_images=frames[1:], duration=200, loop=0); return b.getvalue()


def pdf(pages):
    """pages: [(r, g, b)] - each page 595x842 pt with a large rectangle of that colour (0..1 floats) and a text line."""
    objects = []; kids = []
    font = len(pages) * 2 + 3
    for i, (r, g, b) in enumerate(pages):
        content = (f'{r} {g} {b} rg 60 200 475 500 re f BT /F1 36 Tf 80 760 Td (Page {i + 1}) Tj ET').encode()
        page_no, content_no = 3 + i * 2, 4 + i * 2; kids.append(page_no)
        objects.append((page_no, f'<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Contents {content_no} 0 R /Resources << /Font << /F1 {font} 0 R >> >> >>'.encode()))
        objects.append((content_no, b'<< /Length %d >>\nstream\n' % len(content) + content + b'\nendstream'))
    objects.append((1, b'<< /Type /Catalog /Pages 2 0 R >>'))
    objects.append((2, ('<< /Type /Pages /Kids [%s] /Count %d >>' % (' '.join('%d 0 R' % k for k in kids), len(kids))).encode()))
    objects.append((font, b'<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>'))
    objects.sort()
    out = bytearray(b'%PDF-1.4\n'); offsets = {}
    for n, body in objects: offsets[n] = len(out); out += b'%d 0 obj\n' % n + body + b'\nendobj\n'
    xref = len(out); count = max(offsets) + 1
    out += b'xref\n0 %d\n0000000000 65535 f \n' % count
    for n in range(1, count): out += b'%010d 00000 n \n' % offsets[n]
    out += b'trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n' % (count, xref)
    return bytes(out)


def tone(seconds, hz, rate=48000, channels=2, amplitude=12000):
    n = int(seconds * rate); frames = bytearray()
    for i in range(n):
        v = int(amplitude * math.sin(2 * math.pi * hz * i / rate)); frames += struct.pack('<h', v) * channels
    return bytes(frames)


def wav(seconds, hz, rate=48000):
    data = tone(seconds, hz, rate)
    return b'RIFF' + struct.pack('<I', 36 + len(data)) + b'WAVEfmt ' + struct.pack('<IHHIIHH', 16, 1, 2, rate, rate * 4, 4, 16) + b'data' + struct.pack('<I', len(data)) + data


def avi(segments, w=320, h=240, fps=10, hz=1000, rate=48000):
    """MJPEG video + 16-bit stereo PCM: segments = [(seconds, (r, g, b))]; the sound is a hz tone throughout."""
    frames = []
    for seconds, color in segments:
        jpeg = picture('JPEG', w, h, color, quality=85)
        frames += [jpeg] * int(seconds * fps)
    per_frame = rate // fps; sound = tone(len(frames) / fps, hz, rate)
    def chunk(tag, data): return tag + struct.pack('<I', len(data)) + data + (b'\0' if len(data) % 2 else b'')
    def lst(kind, data): return b'LIST' + struct.pack('<I', len(data) + 4) + kind + data
    avih = struct.pack('<IIIIIIIIIIIIII', 1000000 // fps, 0, 0, 0x10, len(frames), 0, 2, 1 << 20, w, h, 0, 0, 0, 0)
    vstrh = b'vidsMJPG' + struct.pack('<IHHIIIIIIIIhhhh', 0, 0, 0, 0, 1, fps, 0, len(frames), 1 << 20, 0xffffffff, 0, 0, 0, w, h)
    vstrf = struct.pack('<IiiHHIIiiII', 40, w, h, 1, 24, struct.unpack('<I', b'MJPG')[0], w * h * 3, 0, 0, 0, 0)
    astrh = b'auds\0\0\0\0' + struct.pack('<IHHIIIIIIIIhhhh', 0, 0, 0, 0, 4, rate * 4, 0, len(sound) // 4, 1 << 16, 0xffffffff, 4, 0, 0, 0, 0)
    astrf = struct.pack('<HHIIHH', 1, 2, rate, rate * 4, 4, 16)
    hdrl = lst(b'hdrl', chunk(b'avih', avih) + lst(b'strl', chunk(b'strh', vstrh) + chunk(b'strf', vstrf)) + lst(b'strl', chunk(b'strh', astrh) + chunk(b'strf', astrf)))
    movi = bytearray(); index = bytearray()
    for i, frame in enumerate(frames):
        for tag, data in ((b'00dc', frame), (b'01wb', sound[i * per_frame * 4:(i + 1) * per_frame * 4])):
            index += tag + struct.pack('<III', 0x10, len(movi) + 4, len(data)); movi += chunk(tag, data)
    body = b'AVI ' + hdrl + lst(b'movi', bytes(movi)) + chunk(b'idx1', bytes(index))
    return b'RIFF' + struct.pack('<I', len(body)) + body


def tree():
    """{name: bytes} of a small folder tree used in the archive tests."""
    rnd = random.Random(7)
    return {'docs/readme.txt': b'Archive Utility test\n' * 50, 'docs/data.bin': bytes(rnd.getrandbits(8) for _ in range(300000)),
            'docs/deeper/notes.md': '# Grüße\nnaïve café\n'.encode(), 'top.txt': b'top level\n'}


def zip_bytes(files, extra=None):
    b = io.BytesIO()
    with zipfile.ZipFile(b, 'w', zipfile.ZIP_DEFLATED) as z:
        for name, data in files.items(): z.writestr(name, data)
        z.writestr(zipfile.ZipInfo('empty/'), b'')
        for info, data in (extra or []): z.writestr(info, data)
    return b.getvalue()


def tar_bytes(files, mode, links=()):
    b = io.BytesIO()
    with tarfile.open(fileobj=b, mode=mode) as t:
        for name, data in files.items():
            info = tarfile.TarInfo(name); info.size = len(data); info.mode = 0o644; info.mtime = 1700000000; t.addfile(info, io.BytesIO(data))
        for name, target in links:
            info = tarfile.TarInfo(name); info.type = tarfile.SYMTYPE; info.linkname = target; t.addfile(info)
    return b.getvalue()


def hostile_zip():
    entries = []
    for name in ('../evil.txt', '/abs.txt', 'ok/fine.txt'):
        entries.append((zipfile.ZipInfo(name), b'payload ' + name.encode()))
    link = zipfile.ZipInfo('ok/escape'); link.create_system = 3; link.external_attr = (0o120777 << 16); entries.append((link, b'../../../../etc'))
    data = bytearray(zip_bytes({}, entries))
    # a CRC that does not match: corrupt the data of a separate stored entry appended below
    b = io.BytesIO()
    with zipfile.ZipFile(b, 'a' if False else 'w', zipfile.ZIP_STORED) as z:
        z.writestr('crc/broken.txt', b'this text will be changed after the CRC was computed')
        z.writestr('bomb/small.txt', b'\0' * 200000)
    second = bytearray(b.getvalue())
    i = second.find(b'this text'); second[i:i + 4] = b'THAT'                       # CRC mismatch
    # bomb/small.txt: the directory says 100 bytes uncompressed although it holds 200000 (stored: size mismatch too)
    cd = second.find(b'PK\x01\x02', second.find(b'bomb/small.txt') - 64)
    while cd >= 0:
        name_len = struct.unpack_from('<H', second, cd + 28)[0]
        if second[cd + 46:cd + 46 + name_len] == b'bomb/small.txt': struct.pack_into('<I', second, cd + 24, 100)
        cd = second.find(b'PK\x01\x02', cd + 4)
    return bytes(data), bytes(second)


def hostile_tar():
    b = io.BytesIO()
    with tarfile.open(fileobj=b, mode='w', format=tarfile.GNU_FORMAT) as t:
        def add(name, kind=tarfile.REGTYPE, data=b'', link=''):
            info = tarfile.TarInfo(name); info.type = kind; info.linkname = link; info.size = len(data) if kind == tarfile.REGTYPE else 0; info.mode = 0o6755
            t.addfile(info, io.BytesIO(data) if kind == tarfile.REGTYPE else None)
        add('docs/inside.txt', data=b'inside\n')
        add('abslink', tarfile.SYMTYPE, link='/tmp')
        add('uplink', tarfile.SYMTYPE, link='../../..')
        add('goodlink', tarfile.SYMTYPE, link='docs')
        add('goodlink/through.txt', data=b'written through a link?\n')
        add('../up.txt', data=b'escaped\n')
        add('hard', tarfile.LNKTYPE, link='docs/inside.txt')
        add('device', tarfile.CHRTYPE)
        add('setuid.sh', data=b'#!/bin/sh\n')
    return b.getvalue()


def text_files():
    utf16 = '﻿Hallo Welt\r\nGrüße aus Aurora\r\nzweite Zeile\r\n'.encode('utf-16-le')
    latin1 = 'caf\xe9 cr\xe8me br\xfbl\xe9e\nna\xefve\n'.encode('latin-1')
    plain = b'one two one three one\nfind the needle here\n'
    return {'utf16.txt': utf16, 'latin1.txt': latin1, 'plain.txt': plain}
