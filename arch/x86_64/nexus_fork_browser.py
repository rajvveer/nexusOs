"""Optional private, offline Chrome payload for the disposable Fork desktop."""
import hashlib
import io
import json
from pathlib import Path
import posixpath
import tarfile
import tempfile

import chrome
import elfneeded
import runtime


HERE = Path(__file__).resolve().parent
LIB = 'lib/x86_64-linux-gnu/'
APP = 'opt/google/chrome/'
# The desktop invokes the executable directly. Leave out the updater, cron jobs,
# management service, DRM client and other components outside this local demo.
RESOURCES = {
    APP + name for name in (
        'chrome', 'chrome_crashpad_handler', 'chrome-sandbox', 'CHROME_VERSION_EXTRA',
        'chrome_100_percent.pak', 'chrome_200_percent.pak', 'resources.pak',
        'icudtl.dat', 'v8_context_snapshot.bin', 'libvk_swiftshader.so',
        'libvulkan.so.1', 'vk_swiftshader_icd.json', 'default-app-block',
    )
}
# Libraries discovered at run time by GTK, Wayland and the NSS module loader.
DYNAMIC = (
    'libgtk-3.so.0', 'libwayland-cursor.so.0', 'libwayland-egl.so.1',
    'libnssckbi.so', 'libnssdbm3.so', 'libsoftokn3.so', 'libfreebl3.so',
    'libfreeblpriv3.so', 'libsmime3.so', 'libssl3.so', 'libudev.so.1',
    'libnss_files.so.2', 'libnss_dns.so.2', 'libXcursor.so.1',
)


def _archive(record):
    # Unlike chrome.fetch, a cache miss must never trigger a network request.
    leaf = chrome.safe_name(record['url'].rsplit('/', 1)[-1])
    path = chrome.CACHE / leaf
    if path.resolve().parent != chrome.CACHE.resolve() or path.is_symlink():
        raise ValueError('Invalid local browser package path: ' + leaf)
    with path.open('rb') as source:
        data = source.read(record['bytes'] + 1)
    if len(data) != record['bytes'] or hashlib.sha256(data).hexdigest() != record['sha256']:
        raise ValueError('Browser package checksum mismatch: ' + leaf)
    return tarfile.open(fileobj=io.BytesIO(runtime.payload(data)))


def build_files(files, licenses):
    """Extend the in-memory lab tree, preserving existing files and notices."""
    packages = json.loads((HERE / 'chrome-lock.json').read_text(encoding='utf-8'))
    records, links, additions, notices = {}, {}, {}, {}
    for package in packages:
        name = package['name']
        with _archive(package) as archive:
            for item in archive:
                path = chrome.safe_name(item.name)
                if item.isfile() and path == 'usr/share/doc/' + name + '/copyright':
                    notices[name] = archive.extractfile(item).read()
                elif not chrome.wanted(path):
                    continue
                elif posixpath.dirname(path) == 'usr/' + LIB.rstrip('/'):
                    leaf = posixpath.basename(path)
                    if item.isfile():
                        records[leaf] = archive.extractfile(item).read()
                    elif item.issym() and '/' not in item.linkname:
                        links[leaf] = chrome.safe_name(item.linkname)
                elif item.isfile() and (path in RESOURCES or path.startswith(
                        (APP + 'locales/', 'usr/share/alsa/', 'usr/share/glib-2.0/schemas/'))):
                    additions[path] = archive.extractfile(item).read()
    missing = (RESOURCES | {APP + 'locales/en-US.pak'}) - additions.keys()
    if missing:
        raise ValueError('Missing Chrome resources: ' + repr(sorted(missing)))

    # Materialize just the requested SONAME in the loader's search path. Walk
    # dependencies of each newly added ELF, including the dlopen roots above.
    queue = list(DYNAMIC)
    with tempfile.TemporaryDirectory(dir=licenses) as temp:
        scratch = Path(temp) / 'browser.elf'
        for data in additions.values():
            if data.startswith(b'\x7fELF'):
                scratch.write_bytes(data)
                queue.extend(elfneeded.needed(scratch))
        while queue:
            leaf = queue.pop()
            dest = LIB + leaf
            if dest in files or dest in additions:
                continue
            data = records.get(links.get(leaf, leaf))
            if not data or not data.startswith(b'\x7fELF'):
                raise ValueError('Missing browser library: ' + leaf)
            additions[dest] = data
            scratch.write_bytes(data)
            queue.extend(elfneeded.needed(scratch))

    folder = licenses / 'browser'
    folder.mkdir()
    (folder / 'packages.json').write_text(json.dumps(packages, indent=2) + '\n', encoding='utf-8')
    for name, notice in notices.items():
        (folder / (name + '.txt')).write_bytes(notice)
    (folder / 'README.txt').write_text(
        'Private local testing only. Do not redistribute this Chrome-enabled kit.\n'
        'Google Chrome is proprietary and remains subject to the Google Chrome Terms of Service.\n'
        'See chrome://terms and chrome://credits in the browser.\n'
        'The Debian notices for libatomic1, libgcc-s1 and libstdc++6 are in gcc-14-base.txt.\n',
        encoding='utf-8')
    for path, data in additions.items():
        files.setdefault(path, data)
