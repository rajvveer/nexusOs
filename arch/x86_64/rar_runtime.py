"""Pinned amd64 RAR runtime. Return guest paths for overlay_stage without touching any disk image."""
import hashlib
import importlib.util
import io
import os
from pathlib import Path
import tarfile
import tempfile
_debmirror_spec = importlib.util.spec_from_file_location('debmirror', Path(__file__).resolve().parent / 'debmirror.py')
debmirror = importlib.util.module_from_spec(_debmirror_spec); _debmirror_spec.loader.exec_module(debmirror)   # Debian's mirror, then its archive

OUT = Path(__file__).resolve().parent / 'out'
LIB = 'lib/x86_64-linux-gnu/'
RUNTIME = OUT / 'chrome-root/usr' / LIB
# Debian 13. Only named library and copyright files are read. Never run package scripts.
PACKAGES = (
    ('liba/libarchive/libarchive13t64_3.7.4-4+deb13u1_amd64.deb', 350192,
     '12e06195a899e8db371803ed70111fc7302573d3ed84e967d3d48ef2d543ace8', 'libarchive.so.13', 'libarchive.so.13.7.4'),
    ('a/acl/libacl1_2.3.2-2+b1_amd64.deb', 32860,
     '08074f01e384bc07c0c2d79a58cf4a6523f71cf75d1808101c79617656c9a39d', 'libacl.so.1', 'libacl.so.1.1.2302'),
    ('l/lz4/liblz4-1_1.10.0-4_amd64.deb', 63900,
     'c31ec4c7c82755a38b2f3fe066fc0c5518cc91a601a268fbcd19bdacb1f22e1e', 'liblz4.so.1', 'liblz4.so.1.10.0'),
    ('x/xxhash/libxxhash0_0.8.3-2_amd64.deb', 27096,
     '81da7064d56fc044f5db4bb3c1e80ff50a4986dcbbf80d958eeca565b44c157f', 'libxxhash.so.0', 'libxxhash.so.0.8.3'),
)
# Files already unpacked by chrome.py from chrome-lock.json.
SHARED = {'libnettle.so.8': 'libnettle.so.8.10', 'liblzma.so.5': 'liblzma.so.5.8.1',
          'libzstd.so.1': 'libzstd.so.1.5.7', 'libbz2.so.1.0': 'libbz2.so.1.0.4',
          'libxml2.so.2': 'libxml2.so.2.9.14', 'libz.so.1': 'libz.so.1.3.1', 'libm.so.6': 'libm.so.6'}


def cache_dir():
    return Path(os.environ.get('NEXUS_RAR_CACHE') or OUT / 'rar-runtime')


def save(path, data):
    if path.is_symlink():
        raise ValueError(f'Unexpected symlink in RAR cache: {path}')
    if path.exists() and path.read_bytes() == data:
        return
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as tmp:
        tmp.write(data)
    try:
        Path(tmp.name).replace(path)
    finally:
        Path(tmp.name).unlink(missing_ok=True)


def fetch(cache, urls, length, checksum):
    cache.mkdir(parents=True, exist_ok=True)
    target = cache / urls[0].rsplit('/', 1)[1]
    if target.exists():
        if target.is_symlink() or not target.is_file() or target.stat().st_size != length:
            raise ValueError(f'Corrupt cached download: {target}')
        data = target.read_bytes()
        if hashlib.sha256(data).hexdigest() != checksum:
            raise ValueError(f'Corrupt cached download: {target}')
        return data
    for url in urls:
        try:
            with debmirror.open(url, timeout=25) as response:
                data = response.read(length + 1)
            if len(data) != length or hashlib.sha256(data).hexdigest() != checksum:
                raise ValueError(f'Unexpected checksum for {url}')
            save(target, data)
            return data
        except (OSError, ValueError) as error:
            problem = error
    raise RuntimeError(f'Unable to obtain pinned RAR dependency {target.name}: {problem}')


def files(cache=None):
    cache = Path(cache) if cache else cache_dir()
    result = {LIB + soname: RUNTIME / filename for soname, filename in SHARED.items()}
    for path in result.values():
        if not path.is_file():
            raise FileNotFoundError(f'Missing pinned browser runtime dependency: {path}')
    for name, length, checksum, soname, filename in PACKAGES:
        urls = ['https://' + mirror + '/debian/pool/main/' + name for mirror in ('deb.debian.org', 'ftp.debian.org')]
        raw = fetch(cache, urls, length, checksum)
        package = name.rsplit('/', 1)[-1].split('_')[0]
        # Debian ar members have a fixed 60-byte header. The pinned
        # SHA-256 identifies the exact archive before parsing.
        with tarfile.open(fileobj=io.BytesIO(raw[raw.index(b'data.tar.') + 60:])) as tar:
            for src, dest in [('./usr/' + LIB + filename, LIB + soname),
                              (f'./usr/share/doc/{package}/copyright', f'usr/share/doc/{package}/copyright')]:
                path = cache / (soname if dest.startswith(LIB) else package + '.copyright')
                save(path, tar.extractfile(src).read())
                result[dest] = path
    return result


if __name__ == '__main__':
    print('Verified RAR runtime,', len(files()), 'guest files ready.')
