"""Overlay builders never write the base image: tests/x64_overlay.py stages files into a qcow2 beside it.

python -I tests/test_overlay_base.py
"""
from pathlib import Path
import hashlib
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'tests'), str(ROOT / 'arch/x86_64')]
import aurora_vm
import x64_overlay

with tempfile.TemporaryDirectory(prefix='nexus-overlay-') as directory:
    work = Path(directory); base, overlay, flat, back = work / 'base.img', work / 'overlay.qcow2', work / 'flat.img', work / 'back.txt'
    base.write_bytes(bytes(16 << 20)); fatput = aurora_vm.module('overlay_fatput', ROOT / 'userland/fatput.py')
    old, new, long_name = work / 'old.txt', work / 'new.txt', work / 'long.bin'
    old.write_text('old'); new.write_text('new text'); long_name.write_bytes(bytes(range(256)) * 700)
    assert not fatput.edit(['fatput', str(base), 'put', str(old), 'etc/value.txt', 'mkdir', 'empty'])
    before = hashlib.sha256(base.read_bytes()).hexdigest()
    x64_overlay.stage(base, overlay, [(new, 'etc/value.txt'), (long_name, 'home/nexus/A longer file name.bin')])
    assert hashlib.sha256(base.read_bytes()).hexdigest() == before, 'the base image was written'
    subprocess.run([x64_overlay.QEMU_IMG, 'convert', '-O', 'raw', str(overlay), str(flat)], check=True)
    for image, name, want in ((base, 'etc/value.txt', b'old'), (flat, 'etc/value.txt', b'new text'), (flat, 'home/nexus/A longer file name.bin', long_name.read_bytes())):
        fs = fatput.Fat32(str(image), readonly=True)
        try:
            folder, leaf = fs.split(name); entry = fs.find_name(fs.lookup_dir(folder), leaf)[2]
            first = int.from_bytes(entry[20:22], 'little') << 16 | int.from_bytes(entry[26:28], 'little')
            assert fs.read_chain(first, int.from_bytes(entry[28:32], 'little')) == want, (image.name, name)
        finally: fs.close()
print('PASS overlay staging: the files are in the overlay, the base image is unchanged')
