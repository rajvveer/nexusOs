"""Validate pinned GPU packages and run the kernel decoders on real images."""
from pathlib import Path
import argparse
import subprocess
import sys
import struct
import tempfile

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / 'arch/x86_64'))
import firmware_install
sys.path.insert(0, str(root / 'userland'))
import fatput


def roundtrip(folder, packages):
    disk = folder / 'disposable.img'
    base, sectors = fatput.DATA_LBA, 192 * 2048
    with disk.open('xb') as f:
        f.truncate((base + sectors) * 512)
        mbr = bytearray(512)
        mbr[450] = 0x0c
        struct.pack_into('<II', mbr, 454, base, sectors)
        mbr[510:] = b'\x55\xaa'
        f.write(mbr)
    formatter = object.__new__(fatput.Fat32)
    formatter.base, formatter.limit = base * 512, sectors * 512
    formatter.readonly = False
    with disk.open('r+b') as formatter.f:
        formatter.format(sectors)
    subprocess.run([sys.executable, '-I', root / 'arch/x86_64/firmware_install.py',
                    disk, '--gpu-packages', packages], check=True, timeout=180)
    fs = fatput.Fat32(disk, readonly=True)
    try:
        for file in (folder / 'usr').rglob('*'):
            if not file.is_file():
                continue
            parts = file.relative_to(folder).parts
            entry = fs.find_name(fs.lookup_dir(parts[:-1]), parts[-1])[2]
            start = (int.from_bytes(entry[20:22], 'little') << 16) | int.from_bytes(entry[26:28], 'little')
            size = int.from_bytes(entry[28:32], 'little')
            assert fs.read_chain(start, size) == file.read_bytes(), file
    finally:
        fs.f.close()
    print('PASS GPU firmware and package notices read back from temporary FAT32 volume')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('packages', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='nexus-gpufw-') as tmp:
        folder = Path(tmp)
        for data, target in firmware_install.gpu_files(args.packages):
            path = folder / target
            path.parent.mkdir(exist_ok=True, parents=True)
            path.write_bytes(data)
        roundtrip(folder, args.packages)
        exe = folder / 'gpu-firmware.exe'
        subprocess.run([root / 'tools/zig-x86_64-windows-0.15.2/zig.exe', 'cc', '-target', 'x86_64-windows-gnu',
                        '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined',
                        '-fno-sanitize-recover=all', root / 'tests/gpu_firmware_test.c', '-o', exe], check=True)
        subprocess.run([exe], cwd=folder / 'usr/lib/firmware', check=True, timeout=30)


if __name__ == '__main__':
    main()
