"""Fetch verified application runtime libraries; never install or boot an external OS."""
from pathlib import Path
import hashlib
import importlib.util
import io
import tarfile
_debmirror_spec = importlib.util.spec_from_file_location('debmirror', Path(__file__).resolve().parent / 'debmirror.py')
debmirror = importlib.util.module_from_spec(_debmirror_spec); _debmirror_spec.loader.exec_module(debmirror)   # Debian's mirror, then its archive

ROOT = Path(__file__).resolve().parents[2]
URL = 'https://deb.debian.org/debian/pool/main/g/glibc/libc6_2.41-12+deb13u4_amd64.deb'
SHA256 = '967aa62605721081c3eb2a17650611a792aa802d76a6511d1840242623d204c9'
GLIBC_LIBRARIES = ('ld-linux-x86-64.so.2', 'libc.so.6', 'libm.so.6', 'libdl.so.2',
                   'libpthread.so.0', 'librt.so.1', 'libresolv.so.2', 'libutil.so.1')
# kabi3 r3: glibc's pthread_exit/pthread_cancel unwind through libgcc_s.so.1, which it dlopen()s on first use and aborts
# without ("libgcc_s.so.1 must be installed for pthread_exit to work"). Debian 13 libgcc-s1 (source gcc-14; SHA-256 from
# trixie's main/binary-amd64 Packages.xz, as pinned in kabi3-lock.json). License: GPL-3.0+ with the GCC Runtime Library
# Exception, which covers shipping the unmodified runtime library with programs.
LIBGCC_URL = 'https://deb.debian.org/debian/pool/main/g/gcc-14/libgcc-s1_14.2.0-19_amd64.deb'
LIBGCC_SHA256 = '3c71917b490d1a17aed43196a2787a256ecf060526cdb20216a74bedc061b150'
LIBGCC_LIBRARIES = ('libgcc_s.so.1',)
LIBGCC_DOC_URL = 'https://deb.debian.org/debian/pool/main/g/gcc-14/gcc-14-base_14.2.0-19_amd64.deb'   # its copyright file
LIBGCC_DOC_SHA256 = '5b6825de4263824b78c4c51f6476414f3b4e89c2ab63e81dc8b9b5501e867cf6'
LIBRARIES = GLIBC_LIBRARIES + LIBGCC_LIBRARIES   # build.py installs every one in /lib/x86_64-linux-gnu


def fetch(url, sha256, directory):
    """The verified .deb: tools/ (the shared, read-only cache) when it is there, else out/deb-cache (downloaded)."""
    name = url.rsplit('/', 1)[1]
    cache = ROOT / 'tools' / name
    if not cache.exists():
        cache = directory.parent / 'deb-cache' / name
        if not cache.exists():
            cache.parent.mkdir(parents=True, exist_ok=True)
            temporary = cache.with_suffix('.part')
            with debmirror.open(url) as response, temporary.open('wb') as output:
                while block := response.read(1024 * 1024): output.write(block)
            temporary.replace(cache)
    data = cache.read_bytes()
    if hashlib.sha256(data).hexdigest() != sha256:
        raise ValueError('Application runtime archive checksum mismatch: ' + name)
    return data


def payload(data):
    """The data.tar member of a Debian archive (ar)."""
    if data[:8] != b'!<arch>\n': raise ValueError('Invalid Debian archive')
    offset = 8
    while offset + 60 <= len(data):
        header = data[offset:offset + 60]
        length = int(header[48:58]); name = header[:16].decode().strip().rstrip('/')
        body = data[offset + 60:offset + 60 + length]
        if len(body) != length or header[58:60] != b'`\n': raise ValueError('Truncated archive')
        offset += 60 + length + (length & 1)
        if name.startswith('data.tar'): return body
    raise ValueError('Missing archive payload')


def prepare_libgcc(directory):
    with tarfile.open(fileobj=io.BytesIO(payload(fetch(LIBGCC_URL, LIBGCC_SHA256, directory)))) as archive:
        found = set()
        for member in archive:
            leaf = member.name.rsplit('/', 1)[-1]
            if member.isfile() and leaf in LIBGCC_LIBRARIES and member.name.startswith('./usr/lib/'):
                if leaf in found: raise ValueError('Ambiguous library member: ' + leaf)
                (directory / leaf).write_bytes(archive.extractfile(member).read()); found.add(leaf)
    with tarfile.open(fileobj=io.BytesIO(payload(fetch(LIBGCC_DOC_URL, LIBGCC_DOC_SHA256, directory)))) as archive:
        for member in archive:   # (libgcc-s1's /usr/share/doc/libgcc-s1 is a link to gcc-14-base's)
            if member.isfile() and member.name == './usr/share/doc/gcc-14-base/copyright':
                (directory / 'COPYRIGHT.libgcc').write_bytes(archive.extractfile(member).read())
    if found != set(LIBGCC_LIBRARIES) or not (directory / 'COPYRIGHT.libgcc').exists():
        raise ValueError('Missing libgcc runtime library or license')


def prepare(directory):
    directory.mkdir(parents=True, exist_ok=True)
    prepare_libgcc(directory)
    data = fetch(URL, SHA256, directory)
    if data[:8] != b'!<arch>\n': raise ValueError('Invalid Debian archive')
    offset = 8
    while offset + 60 <= len(data):
        header = data[offset:offset + 60]
        length = int(header[48:58]); name = header[:16].decode().strip().rstrip('/')
        body = data[offset + 60:offset + 60 + length]
        if len(body) != length or header[58:60] != b'`\n': raise ValueError('Truncated archive')
        offset += 60 + length + (length & 1)
        if not name.startswith('data.tar'): continue
        directory.mkdir(parents=True, exist_ok=True)
        found = set()
        with tarfile.open(fileobj=io.BytesIO(body)) as archive:
            for member in archive:
                leaf = member.name.rsplit('/', 1)[-1]
                if not member.isfile(): continue
                if leaf in GLIBC_LIBRARIES and member.name.startswith('./usr/lib/'):
                    if leaf in found: raise ValueError('Ambiguous library member: ' + leaf)
                    (directory / leaf).write_bytes(archive.extractfile(member).read()); found.add(leaf)
                elif member.name == './usr/share/doc/libc6/copyright':
                    (directory / 'COPYRIGHT.glibc').write_bytes(archive.extractfile(member).read())
        if found != set(GLIBC_LIBRARIES) or not (directory / 'COPYRIGHT.glibc').exists():
            raise ValueError('Missing runtime library or license: ' + repr(set(GLIBC_LIBRARIES) - found))
        return
    raise ValueError('Missing archive payload')


if __name__ == '__main__':
    prepare(Path(__file__).resolve().parent / 'out/runtime')
    print('Verified unmodified glibc and libgcc_s application libraries and licenses extracted')
