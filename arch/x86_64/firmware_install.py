"""Install the pinned device firmware (arch/x86_64/firmware-lock.json) onto a NexusOS disk image.

    python -I arch/x86_64/firmware_install.py <disk.img> [--check] [--download CACHE] [--mt7922 DIR] [--gpu-packages DIR]

Every file is checked against the lock (size + SHA-256) before anything is written: the copies in
arch/x86_64/firmware/ by default, or files fetched from the pinned linux-firmware URLs into CACHE (--download).
The files land in usr/lib/firmware/<name> (Debian's merged /usr; the kernel looks in /lib/firmware first, then
/usr/lib/firmware), with their licence files in usr/share/doc/nexus-firmware/. FAT32 disks are written with
the Rust fatput installer, ext4 roots with userland/ext4put.py (detected from the partition table). --check only verifies.
--mt7922 additionally installs the three pinned RZ616 files and LICENCE.mediatek supplied in DIR.
The files may be flat or in linux-firmware layout (mediatek/ and LICENSES/). No automatic RZ616 download.
--gpu-packages reads firmware-amd-graphics.deb and firmware-nvidia-graphics.deb from DIR.
Stop the VM that uses the disk first."""
import argparse
import hashlib
import json
import pathlib
import struct
import subprocess
import sys
import tempfile
import urllib.request

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def fetch(url):
    if not url.startswith('https://git.kernel.org/'):
        raise SystemExit(f'refusing to download from an unpinned host: {url}')
    with urllib.request.urlopen(url, timeout=120) as response:
        return response.read()


def collect(lock, cache):
    items = []
    for entry in lock['licenses'] + lock['files']:
        source = HERE.parent.parent / entry['in_tree']
        if cache:
            source = pathlib.Path(cache) / entry['name']
            if not source.exists() or sha256(source.read_bytes()) != entry['sha256']:
                source.parent.mkdir(parents=True, exist_ok=True)
                source.write_bytes(fetch(entry['url']))
        data = source.read_bytes()
        # A Windows checkout can convert the in-tree notice to CRLF. Only
        # accept (and install) the exact canonical bytes covered by the pin.
        if not cache and entry in lock['licenses']:
            data = data.replace(b'\r\n', b'\n')
        if len(data) != entry['bytes'] or sha256(data) != entry['sha256']:
            raise SystemExit(f"{entry['name']}: size/SHA-256 differs from firmware-lock.json ({source})")
        target = entry.get('install') or 'usr/share/doc/nexus-firmware/' + entry['name']
        items.append((data, target))
    return items


def mt7922_files(lock, directory):
    """Require a matching licence alongside the opt-in images before calling either image writer."""
    items = []
    for group, dest in [('inventory_licenses', 'usr/share/doc/nexus-firmware/'), ('inventory', 'usr/lib/firmware/')]:
        for entry in lock[group]:
            name = entry['name']
            source = directory / pathlib.Path(name).name
            if not source.is_file():
                source = directory / ('LICENSES/' + name if group == 'inventory_licenses' else name)
            data = source.read_bytes() if source.is_file() and source.stat().st_size == entry['bytes'] else b''
            if len(data) != entry['bytes'] or sha256(data) != entry['sha256']:
                raise SystemExit(f'{source}: missing or differs from firmware-lock.json')
            items.append((data, dest + name))
    return items


def gpu_files(folder):
    """Only read named regular files from the two pinned archives. No symlink extraction."""
    import io
    import re
    import tarfile
    packages = json.loads((HERE / 'hardware-packages.json').read_text())
    pins = {}
    for line in (HERE / 'gpu_firmware.inc').read_text().splitlines():
        if line.startswith('/*'):
            continue
        match = re.fullmatch(r'GPU_FILE\(\w+, "([\w./-]+)", (\d+), "([0-9a-f]{64})"\)', line)
        if not match:
            raise ValueError('malformed GPU pin')
        path, length, digest = match.groups()
        pins['usr/lib/firmware/' + path] = (int(length), digest)
    items = []
    for vendor in ('amd', 'nvidia'):
        name = f'firmware-{vendor}-graphics'
        expected = packages[name]
        path = folder / (name + '.deb')
        if path.stat().st_size != expected['size']:
            raise SystemExit(f'{path}: unexpected package size')
        data = path.read_bytes()
        if sha256(data) != expected['sha256']:
            raise SystemExit(f'{path}: package SHA-256 mismatch')
        offset = data.index(b'data.tar.') + 60
        licence = 'usr/share/doc/' + name + '/copyright'
        found = False
        with tarfile.open(fileobj=io.BytesIO(data[offset:]), mode='r|*') as archive:
            for entry in archive:
                target = entry.name.removeprefix('./')
                if entry.isfile() and (target in pins or target == licence):
                    blob = archive.extractfile(entry).read()
                    if target == licence:
                        found = True
                    elif (len(blob), sha256(blob)) != pins.pop(target):
                        raise SystemExit(f'{target}: GPU firmware pin mismatch')
                    items.append((blob, target))
        if not found:
            raise SystemExit(f'{licence}: package notice missing')
    if pins:
        raise SystemExit(f'missing GPU firmware {list(pins)}')
    print(f'{len(items) - 2} GPU files and two package notices verified')
    return items


def ext4_root(disk):
    """True when the image carries an ext4 root (MBR type 0x83 partition or a whole-disk ext4)."""
    with open(disk, 'rb') as f:
        mbr = f.read(512)
        offsets = [0]
        if mbr[510:512] == b'\x55\xaa':
            for i in range(4):
                entry = mbr[446 + 16 * i: 462 + 16 * i]
                if entry[4] == 0x83:
                    offsets.append(struct.unpack_from('<I', entry, 8)[0] * 512)
        for offset in offsets:
            f.seek(offset + 1024 + 56)
            if f.read(2) == b'\x53\xef':
                return True
    return False


def main(argv):
    if len(argv) < 2 or argv[1].startswith('-'):
        print(__doc__); return 2
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('disk', type=pathlib.Path)
    parser.add_argument('--download', type=pathlib.Path, metavar='CACHE')
    parser.add_argument('--check', action='store_true')
    parser.add_argument('--mt7922', type=pathlib.Path, metavar='DIR')
    parser.add_argument('--gpu-packages', type=pathlib.Path, metavar='DIR')
    args = parser.parse_args(argv[1:])
    disk, check, cache = args.disk, args.check, args.download
    lock = json.loads((HERE / 'firmware-lock.json').read_text())
    items = collect(lock, cache)
    if args.mt7922:
        items += mt7922_files(lock, args.mt7922)
    print(f'{len(items)} files verified against firmware-lock.json (linux-firmware {lock["linux_firmware_tag"]})')
    if args.gpu_packages:
        items += gpu_files(args.gpu_packages)
    if check:
        return 0
    if not disk.exists():
        raise SystemExit(f'{disk}: no such disk image')
    if ext4_root(disk):
        command = [sys.executable, '-I', str(ROOT / 'userland/ext4put.py'), str(disk), '--mode', '644']
    else:
        command = ['cargo', 'run', '--quiet', '--release', '--locked', '--manifest-path',
                   str(ROOT / 'userland/native/Cargo.toml'), '--bin', 'fatput', '--', str(disk)]
    # Feed the image writer the verified bytes even if the input directory changes.
    with tempfile.TemporaryDirectory(prefix='nexus-fw-') as staging:
        for index, (data, target) in enumerate(items):
            source = pathlib.Path(staging) / str(index)
            source.write_bytes(data)
            command += ['put', str(source), target]
        subprocess.run(command, check=True)
    print(f'installed into {disk} ({"ext4" if ext4_root(disk) else "FAT32"}): ' + ', '.join(t for _, t in items))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
