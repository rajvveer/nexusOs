"""Build the clean Aurora lab image offline, without reading an installed desktop.

Example: python -I arch/x86_64/nexus_fork_runtime.py DEST --apt-cache DEBIAN
The cache is a Debian mirror directory containing pool/. Add --desk-cache DIR
for the pinned Noto fonts in DIR/debs. No maintainer scripts are executed.
"""
import argparse
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import posixpath
import shutil
import struct
import sys
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
OUT = HERE / 'out'
if os.environ.get('NEXUS_FS_NATIVE'):
    raise ValueError('Unset NEXUS_FS_NATIVE for the offline image builder.')
sys.path.insert(0, str(HERE))
import aurora
import chrome
import elfneeded
import runtime

SIZE = 160 << 20
BROWSER_SIZE = 1024 << 20
CHROME_ARGS = b"""/opt/google/chrome/chrome
--ozone-platform=wayland
--disable-gpu
--no-first-run
--no-default-browser-check
--disable-background-networking
--ipc-connection-timeout=120
--user-data-dir=/home/nexus/chrome-desktop-profile
chrome://newtab/
"""
LIB = 'lib/x86_64-linux-gnu/'
PACKAGES = """
dash coreutils grep sed libacl1 libattr1 libcap2 libgmp10 libselinux1 libffi8
libwayland-client0 libwayland-server0 libfreetype6 libharfbuzz0b libxkbcommon0
libbz2-1.0 libpng16-16t64 libbrotli1 libglib2.0-0t64 libgraphite2-3 libpcre2-8-0
xkb-data zlib1g libc6 libgcc-s1 gcc-14-base libatomic1 libexpat1 libfontconfig1
libpython3.13-minimal python3.13-minimal libssl3t64 libzstd1 fonts-liberation
""".split()
COMMANDS = """
cat chmod cp cut date echo false grep head id ls mkdir mv pwd rm rmdir sed seq sh
sleep sort tail tee touch tr true uname uniq wc whoami basename dirname printf
""".split()
# The Debian loader searches /lib/x86_64-linux-gnu by default. Materialize the
# SONAME files directly there, including libraries loaded on demand by Aurora.
LIBRARIES = """
libacl.so.1 libattr.so.1 libcap.so.2 libgmp.so.10 libselinux.so.1 libffi.so.8
libwayland-client.so.0 libwayland-server.so.0 libfreetype.so.6 libharfbuzz.so.0
libxkbcommon.so.0 libbz2.so.1.0 libpng16.so.16 libbrotlidec.so.1 libbrotlicommon.so.1
libglib-2.0.so.0 libgraphite2.so.3 libpcre2-8.so.0 libz.so.1 libatomic.so.1
libexpat.so.1 libfontconfig.so.1 libcrypto.so.3 libssl.so.3 libzstd.so.1
""".split()
FONTS = ('LiberationMono-Regular.ttf', 'LiberationMono-Bold.ttf', 'LiberationSans-Regular.ttf', 'NotoSansDevanagari-Regular.ttf', 'NotoSansBengali-Regular.ttf',
         'NotoSansGujarati-Regular.ttf', 'NotoSansTamil-Regular.ttf', 'NotoSansGurmukhi-Regular.ttf')
DIRECTORIES = ('nexus', 'tmp', 'var/tmp', 'run/user/1000', 'var/cache/fontconfig', 'var/log',
               'home/nexus/Project', 'home/nexus/Desktop', 'home/nexus/Documents', 'home/nexus/Downloads')


def pins(desk):
    # fork-python-lock.json comes from trixie main/binary-amd64 Packages.xz
    # verified against desk-lock.json's suites.trixie.packages_xz_sha256.
    locked = {p['name']: p for lock in ('apps', 'chrome', 'fork-python')
              for p in json.loads((HERE / (lock + '-lock.json')).read_text(encoding='utf-8'))}
    packages = [locked[name] for name in PACKAGES]
    if desk:
        records = json.loads((HERE / 'desk-lock.json').read_text(encoding='utf-8'))['packages']
        packages.append(next(p for p in records if p['name'] == 'fonts-noto-core'))
    return packages


def payload(record, apt, desk):
    relative = record['url'].split('/debian/', 1)[1]
    candidates = [chrome.CACHE / relative.split('/')[-1], apt / relative, apt / relative.replace('+', '%2b')]
    if desk and record['name'] == 'fonts-noto-core':
        candidates.insert(0, desk / record['filename'])
    for path in candidates:
        if not path.is_file():
            continue
        with path.open('rb') as source:
            data = source.read(record['bytes'] + 1)
        if len(data) != record['bytes'] or hashlib.sha256(data).hexdigest() != record['sha256']:
            raise ValueError('Debian package checksum mismatch: ' + str(path))
        return io.BytesIO(runtime.payload(data))
    raise FileNotFoundError('Missing verified package in local cache: ' + relative)


def guest_files(packages, apt, desk, licenses):
    # Restrict the import to exact paths and two data trees. Never extract a
    # Debian tarball onto the host or copy a symlink into the guest.
    wanted = {'usr/bin/' + name: 'bin/' + name for name in COMMANDS}
    wanted.update({'usr/bin/env': 'usr/bin/env', 'usr/bin/python3.13': 'usr/bin/python3',
                   'usr/lib64/ld-linux-x86-64.so.2': 'lib64/ld-linux-x86-64.so.2'})
    wanted.update({'usr/' + LIB + name: LIB + name for name in runtime.LIBRARIES + tuple(LIBRARIES)})
    records, links = {}, {}
    for package in packages:
        name = package['name']
        with tarfile.open(fileobj=payload(package, apt, desk)) as archive:
            for item in archive:
                path = chrome.safe_name(item.name)
                if path.startswith(('usr/share/X11/xkb/', 'usr/lib/python3.13/')) and not item.isdir():
                    wanted[path] = path
                if path.startswith('usr/share/fonts/') and posixpath.basename(path) in FONTS:
                    wanted[path] = path
                if item.isfile() and path == 'usr/share/doc/' + name + '/copyright':
                    (licenses / (name + '.txt')).write_bytes(archive.extractfile(item).read())
                elif path in wanted or path.startswith(('usr/' + LIB, 'usr/bin/', 'etc/python3.13/')):
                    if item.isfile():
                        records[path] = archive.extractfile(item).read()
                    elif item.issym():
                        links[path] = posixpath.normpath(posixpath.join(posixpath.dirname(path), item.linkname)).lstrip('/')
    for name in ('libgcc-s1', 'libatomic1'):
        shutil.copyfile(licenses / 'gcc-14-base.txt', licenses / (name + '.txt'))
    for package in packages:
        if not (licenses / (package['name'] + '.txt')).is_file():
            raise ValueError('Missing copyright notice for ' + package['name'])
    files = {}
    for path, dest in wanted.items():
        target = links.get(path, path)
        if target not in records:
            raise ValueError(f'Missing file in locked packages: {path} -> {target}')
        files[dest] = records[target]
    files.update({
        'sbin/init': (OUT / 'desktop.elf').read_bytes(),
        'bin/aurora-app': (OUT / 'aurora_app.elf').read_bytes(),
        'etc/passwd': b'root:x:0:0:root:/root:/bin/sh\nnexus:x:1000:1000:nexus:/home/nexus:/bin/sh\n',
        'etc/group': b'root:x:0:\ntty:x:5:\nnexus:x:1000:\n',
        'etc/shells': b'/bin/sh\n',
        'etc/fonts/fonts.conf': (b'<?xml version="1.0"?>\n<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">\n'
                                 b'<fontconfig><dir>/usr/share/fonts</dir>'
                                 b'<alias><family>monospace</family><prefer><family>Liberation Mono</family></prefer></alias>'
                                 b'<cachedir>/tmp/fork-font-cache</cachedir></fontconfig>\n'),
    })
    for path in ('usr/lib/python3.13/encodings/utf_8.py', 'usr/lib/python3.13/os.py', 'usr/share/X11/xkb/rules/evdev'):
        if not files.get(path):
            raise ValueError('Missing runtime data: ' + path)
    return files


def verify_elf(files, scratch):
    for name, data in files.items():
        if data.startswith(b'\x7fELF'):
            scratch.write_bytes(data)
            for lib in elfneeded.needed(scratch):
                if LIB + lib not in files:
                    raise ValueError(f'Missing {lib} required by {name}')


def make_disk(path, files, size=SIZE):
    fat = aurora.fat
    start = fat.DATA_LBA
    total = size // fat.SECTOR - start
    with path.open('xb') as image:
        aurora.storage.sparse(image)
        image.truncate(size)
        mbr = bytearray(fat.SECTOR)
        mbr[446 + 4] = 0x0c
        struct.pack_into('<II', mbr, 446 + 8, start, total)
        mbr[510:512] = b'\x55\xaa'
        image.write(mbr)
        # Format only the partition we just created. Fat32's normal
        # constructor deliberately refuses to initialize an existing MBR.
        volume = fat.Fat32.__new__(fat.Fat32)
        volume.f, volume.base, volume.limit = image, start * fat.SECTOR, total * fat.SECTOR
        volume.format(total)
    with contextlib.closing(fat.Fat32(path)) as fs:
        fs.stamp = lambda: (0x5821, 0)  # fixed FAT timestamp for repeatable builds
        for directory in DIRECTORIES:
            fs.lookup_dir(directory.split('/'), create=True)
        for name, data in sorted(files.items()):
            parts = name.split('/')
            parent = fs.lookup_dir(parts[:-1], create=True)
            if fs.find_name(parent, parts[-1]):
                raise ValueError('Conflicting FAT path: ' + name)
            first = fs.alloc((len(data) + fs.cl_bytes - 1) // fs.cl_bytes)
            if data:
                fs.write_chain(first, data)
            fs.create_entry(parent, parts[-1], 0x20, first, len(data))
        fs.flush_fat()
    with contextlib.closing(fat.Fat32(path, readonly=True)) as fs:
        records, _ = aurora.inventory(fs)
        actual = {p: entry['sha256'] for p, entry in records.items() if not entry['directory']}
        if actual != {p: hashlib.sha256(data).hexdigest() for p, data in files.items()}:
            raise ValueError('FAT read-back did not match the runtime manifest.')
        if not all(records.get(path, {}).get('directory') for path in DIRECTORIES):
            raise ValueError('Missing runtime directory.')


def build(dest, apt, desk=None, *, browser=False):
    if os.path.lexists(dest):
        raise FileExistsError('Choose a new runtime directory.')
    dest.parent.mkdir(parents=True, exist_ok=True)
    packages = pins(desk)
    with tempfile.TemporaryDirectory(prefix='.lab-', dir=dest.parent) as temp:
        folder = Path(temp) / 'runtime'
        licenses = folder / 'licenses'
        licenses.mkdir(parents=True)
        shutil.copyfile(ROOT / 'LICENSE', licenses / 'NexusOS.txt')
        shutil.copyfile(HERE / 'fonts/README.txt', licenses / 'Aileron.txt')
        info = [{k: item[k] for k in ('name', 'version', 'url', 'sha256')} for item in packages]
        (licenses / 'packages.json').write_text(json.dumps(info, indent=2) + '\n', encoding='utf-8')
        files = guest_files(packages, apt, desk, licenses)
        verify_elf(files, Path(temp) / 'check.elf')
        if browser:
            from nexus_fork_browser import build_files
            build_files(files, licenses)
            if not files.get('opt/google/chrome/chrome', b'').startswith(b'\x7fELF'):
                raise ValueError('Missing Chrome executable.')
            files['nexus/chrome-desktop.args'] = CHROME_ARGS
        make_disk(folder / 'base.img', files, BROWSER_SIZE if browser else SIZE)
        shutil.copyfile(OUT / 'nexus64.img', folder / 'kernel.img')
        hashes = {name: aurora.digest(folder / name) for name in ('base.img', 'kernel.img')}
        hashes['ghost'] = 1
        hashes['live_apps'] = 1
        if browser:
            hashes['chrome'] = 1
        (folder / 'runtime.json').write_text(json.dumps(hashes, indent=2) + '\n', encoding='utf-8')
        folder.rename(dest)
    print(f'Built {dest} from {len(packages)} verified base packages, {len(files)} files, '
          f'{sum(map(len, files.values())) / (1 << 20):.1f} MiB of data.')
    print(json.dumps(hashes, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dest', type=Path)
    parser.add_argument('--apt-cache', type=Path, required=True)
    parser.add_argument('--desk-cache', type=Path)
    parser.add_argument('--with-chrome', action='store_true', help='Add Chrome from the local locked package cache.')
    args = parser.parse_args()
    build(args.dest, args.apt_cache, args.desk_cache, browser=args.with_chrome)
