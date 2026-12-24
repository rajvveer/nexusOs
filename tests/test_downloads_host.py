"""Host test of the package downloads of a fresh clone (arch/x86_64/wine_install.py fetch_package), without the network.

    python -I tests/test_downloads_host.py

Eight threads fill a cache folder that does not exist yet, as debian_base.py does on the first build: every package has to
arrive. A package with a wrong checksum or size, a name that leaves the folder and a link out of the folder are refused.
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import hashlib
import io
import os
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import wine_install as wi   # noqa: E402


def package(number, data, **changes):
    name = 'lib%d' % number
    return {'filename': 'debs/%s_1.0_amd64.deb' % name, 'name': name, 'version': '1.0', 'bytes': len(data), 'snapshot': None,
            'sha256': hashlib.sha256(data).hexdigest(), 'url': 'https://deb.debian.org/debian/pool/main/%s.deb' % name, **changes}


def refused(entry, cache, reason):
    try: wi.fetch_package(entry, cache)
    except wi.InstallError as error: assert reason in str(error), 'refused for another reason: %s' % error
    else: raise AssertionError('accepted: %r' % entry)


def main():
    contents = {package(n, b'')['url']: b'package %d ' % n * 500 for n in range(48)}
    def no_network(*_): raise OSError('no network in this test')
    wi.open_url = lambda url, hosts: io.BytesIO(contents[url]); wi.fetch_url = no_network
    with tempfile.TemporaryDirectory() as folder:
        folder = Path(folder)
        for attempt in range(40):
            cache = folder / str(attempt) / 'cache'; entries = [package(n, data) for n, data in enumerate(contents.values())]
            with ThreadPoolExecutor(8) as pool: paths = list(pool.map(lambda entry: wi.fetch_package(entry, cache), entries))
            assert [p.read_bytes() for p in paths] == list(contents.values()), 'a package has the wrong contents'
        print('ok: 40 fresh cache folders, 48 packages each, 8 threads')
        good = contents[entries[0]['url']]; cache = folder / 'refused'
        refused(package(0, good, sha256='0' * 64), cache, 'verification failed')
        refused(package(0, good, bytes=len(good) - 1), cache, 'oversized download')
        refused(package(0, good, bytes=len(good) + 1), cache, 'verification failed')
        for name in ('debs/../lib0_1.0_amd64.deb', '../debs/lib0_1.0_amd64.deb', 'debs/a/lib0_1.0_amd64.deb', 'debs/lib0.exe', 'other/lib0_1.0_amd64.deb'):
            refused(package(0, good, filename=name), cache, 'bad file name')
        assert not list((cache / 'debs').iterdir()), 'a refused package stayed in the cache'
        (folder / 'elsewhere').mkdir()
        try: os.symlink(folder / 'elsewhere/lib0.deb', cache / 'debs/lib0_1.0_amd64.deb')
        except OSError: print('skipped: links out of the cache (this account may not create symbolic links)')
        else: refused(package(0, good), cache, 'escapes')
        print('ok: wrong checksum, wrong size, bad names')
    print('PASS downloads')


if __name__ == '__main__': main()
