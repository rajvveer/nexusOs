"""python -I tests/test_aurora_archive.py

Run Aurora's file, save, dispatch and archive tests as /sbin/init on freshly formatted offline FAT32
and ext4 fixtures. Requires the built kernel and unpacked browser runtime.
"""
from pathlib import Path
import binascii
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'
RUNTIME = OUT / 'chrome-root/usr/lib/x86_64-linux-gnu'
sys.path.insert(0, str(ROOT / 'userland'))
import ext4lib
import fatput
sys.path.insert(0, str(ROOT / 'arch/x86_64'))
import rar_runtime


def rar4(entries):
    """Write tiny RAR 4 store-mode records with valid checksums for path tests."""
    def header(kind, flags, data=b''):
        body = struct.pack('<BHH', kind, flags, len(data) + 7) + data
        return struct.pack('<H', zlib.crc32(body) & 0xffff) + body

    archive = b'Rar!\x1a\x07\x00' + header(0x73, 0, bytes(6))
    for name, data in entries:
        meta = struct.pack('<IIBIIBBHI', len(data), len(data), 3, zlib.crc32(data), 0x58210000,
                           20, 0x30, len(name), 0o100644)
        archive += header(0x74, 0x8000, meta + name) + data
    return archive + header(0x7b, 0x4000)


def rar_fixtures(work):
    base = 'https://raw.githubusercontent.com/libarchive/libarchive/v3.8.1/libarchive/test/test_read_format_rar'
    samples = {'classic': rar4([(b'folder\\note.txt', b'Hello NexusOS')]),
               'unsafe': rar4([(b'safe', b'first'), (b'..\\escaped', b'never publish')]),
               'duplicate': rar4([(b'note', b'first'), (b'note', b'second')])}
    for name, length, sha in (
            ('windows', 1175, 'd934dc7895212d468a2d44111e77d95536d79c3c9eae56690667d483ae9419d7'),
            ('compressed', 657, '7a87af5035430d2307f9a183b2da8a71c95b3c0a5b8e8d1f172ef3343d4b8620'),
            ('symlink', 316, '7c159d88ca351a8324e2d85c9455d26e86e7df4c79f46ee3db9bfb5a89ffdd44')):
        suffix = '_' if name == 'windows' else '5_'
        raw = rar_runtime.fetch(rar_runtime.cache_dir(), [base + suffix + name + '.rar.uu'], length, sha)
        samples[name] = b''.join(binascii.a2b_uu(line) for line in raw.splitlines()[1:-1])
    # A genuine split RAR 5 stream. Both files cross volume boundaries.
    digests = (
        '93481eb23735afd0b5c527a04585b6d79f0f821ce14d33e0c788c243a54e3e49',
        'fb00b8cacdeb055197595a3d0ce61095b401aecd945880a14114b9c95ffc7552',
        '25252a3834839995d2de6de48b1e005747140042ca771cad24d58b5e8093b3c9',
        '84ac4783f777f36ebc7a9149a5a8619409503fa82549b44e5b9b52db4a517f7c',
        '012ada9608abb5587924a0e8c6db5bbee675ee46987497fe2bac31cd8fafe155',
        '81769852ce98c052a1eb08a4dc4a5392bd008f8ac24ef5498b0207d0ff9397db',
        '12a3e733a6b3903e1b0b270d589c1c21581e1bd9876f5ac3cb6db810a186fc25',
        '4b4f05f2d91e8f49c8628fee67e90877c0bb9402a830497a8f0b185a21ac92e6',
    )
    for part, digest in enumerate(digests, 1):
        name = f'multiarchive.part{part:02}'
        raw = rar_runtime.fetch(rar_runtime.cache_dir(), [base + '5_' + name + '.rar.uu'],
                                21226 if part < 8 else 12752, digest)
        samples[name] = b''.join(binascii.a2b_uu(line) for line in raw.splitlines()[1:-1])
        samples[f'broken.part{part:02}'] = samples[name]
    bad = bytearray(samples['broken.part05'])
    bad[700] ^= 1
    samples['broken.part05'] = bytes(bad)
    samples['missing.part01'] = samples['multiarchive.part01']
    samples['wrong.part01'] = samples['multiarchive.part01']
    samples['wrong.part02'] = samples['multiarchive.part03']
    samples['short.part01'] = samples['multiarchive.part01']
    samples['short.part02'] = samples['multiarchive.part02'][:-40]
    for part, digest in enumerate((
            '27a0510a1efc95bc2c407326c5af8615314fc37c5a4c39041693bc200a1b0180',
            'cee2fdd30ab1302e607289303f24fbe4a9362e5b87af0a63ee52d9f5ee3dec52',
            'ccb5fd25a87790b3beb2722d11a4a69d13684002b31f87e8a0cdbf78e33c83dd'), 1):
        name = f'multivolume_single_file.part{part}'
        url = base.rsplit('/', 1)[0] + '/test_rar_' + name + '.rar.uu'
        raw = rar_runtime.fetch(rar_runtime.cache_dir(), [url], 9707 if part < 3 else 8921, digest)
        samples[name] = b''.join(binascii.a2b_uu(line) for line in raw.splitlines()[1:-1])
        samples[f'damaged.part{part}'] = samples[name]
    bad = bytearray(samples['damaged.part2'])
    bad[700] ^= 1
    samples['damaged.part2'] = bytes(bad)
    samples['truncated'] = samples['compressed'][:200]
    samples['checksum'] = samples['classic'].replace(b'Hello', b'Bad!!')
    for name, data in samples.items():
        path = work / (name + '.rar')
        path.write_bytes(data)
        yield path, 'fixtures/' + path.name


def run_case(work, binary, kind):
    disk = work / (kind + '.img')
    serial = work / (kind + '.log')
    files = [(binary, 'sbin/init'),
             (RUNTIME / 'ld-linux-x86-64.so.2', 'lib64/ld-linux-x86-64.so.2'),
             (RUNTIME / 'libc.so.6', 'lib/x86_64-linux-gnu/libc.so.6')]
    files.extend((src, dest) for dest, src in rar_runtime.files().items())
    files.extend(rar_fixtures(work))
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
            'AURORA NAMESPACE TEST PASSED', 'AURORA FILES TEST PASSED', 'AURORA RAR TEST PASSED',
            'AURORA ARCHIVE TEST PASSED', 'AURORA BACKEND TEST PASSED')) or 'INIT SESSION RETURNED' not in log
            or 'KERNEL_FAULT' in log or 'USER_FAULT' in log):
        raise AssertionError(log[-3500:])
    print(f'{kind} files, ZIP, single and split RAR 4 and RAR 5, and backend tests passed')


def main():
    with tempfile.TemporaryDirectory(prefix='aurora-archives-') as tmp:
        work = Path(tmp)
        binary = work / 'archive.elf'
        zig = shutil.which('zig') or str(ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe')
        subprocess.run([zig, 'cc', '-target', 'x86_64-linux-gnu.2.41', '-DNEXUS_HOSTED=1', '-DNEXUS_AURORA=1',
                        '-ffunction-sections', '-DAURORA_RAR_FIXTURES',
                        '-fdata-sections', '-Wl,--gc-sections', '-Wall', '-Wextra', '-Werror', '-O2', '-fPIE', '-pie',
                        '-x', 'c', str(ROOT / 'tests/aurora_extra_test.c'), '-o', str(binary)], check=True)
        shutil.copyfile(OUT / 'nexus64.img', work / 'kernel.img')
        for kind in ('fat', 'ext4'):
            run_case(work, binary, kind)


if __name__ == '__main__':
    main()
