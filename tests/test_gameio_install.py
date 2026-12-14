"""arch/x86_64/gameio_install.py on a small scratch FAT32 image (no VM): install, idempotence, status, --only, refusal
of foreign files and of the launcher's disk path, uninstall restoring Debian's files byte for byte.

    python -I tests/test_gameio_install.py WORK [--wine-cache DIR]

The image gets the three files of the pinned Debian libwine package the installer looks at (winebus.so, winealsa.so,
wine.inf: taken from the cached .deb of wine-lock.json); out/gameio must exist (gameio_install.py build)."""
from pathlib import Path, PurePosixPath
import argparse
import hashlib
import importlib.util
import json
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]; HERE = ROOT / 'arch/x86_64'


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


ap = argparse.ArgumentParser(description=__doc__.split('\n')[0]); ap.add_argument('work', type=Path); ap.add_argument('--wine-cache', type=Path)
args = ap.parse_args(); WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
gi = module('gameio_install_test', HERE / 'gameio_install.py'); wi = module('gameio_test_wine_install', HERE / 'wine_install.py'); fatput = module('gameio_test_fatput', ROOT / 'userland/fatput.py')
cache = args.wine_cache or module('gameio_test_paths', HERE / 'nexus_paths.py').cache('wine')
entry = next(e for e in json.loads((HERE / 'wine-lock.json').read_text())['packages'] if e['name'] == 'libwine')
WANTED = {'usr/lib/x86_64-linux-gnu/wine/x86_64-unix/winebus.so', gi.ALSA_GUEST, gi.INF_GUEST}; original = {}
with wi.ai.open_payload(entry, wi.fetch_package(entry, cache)) as archive:
    for member in archive:
        name = wi.ai.safe_member(member.name)
        if member.isfile() and name in WANTED: original[name] = archive.extractfile(member).read()
assert set(original) == WANTED, sorted(original)
disk = WORK / 'gameio-test.img'; disk.unlink(missing_ok=True)
with disk.open('wb') as f: f.truncate(96 << 20)
fs = fatput.Fat32(str(disk), create=True); fs.close()
puts = ['fatput', str(disk)]
for name, data in original.items():
    host = WORK / PurePosixPath(name).name; host.write_bytes(data); puts += ['put', str(host), name]
assert fatput.edit(puts) == 0
passed = failed = 0


def check(name, ok, detail=''):
    global passed, failed
    print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:300]), flush=True)
    if ok: passed += 1
    else: failed += 1


def sha(data): return hashlib.sha256(data).hexdigest()
def tool(*words): return subprocess.run([sys.executable, '-I', str(HERE / 'gameio_install.py'), *map(str, words)], capture_output=True, text=True)
def on_disk(name):
    d = gi.Disk(disk, readonly=True)
    try: return d.read(name)
    finally: d.close()


built, info = gi.built()
r = tool('install', disk, '--only', 'sdl'); record = json.loads(on_disk(gi.RECORD))
check('install --only sdl puts SDL and its licence, nothing of Wine is touched', r.returncode == 0 and on_disk(gi.SDL_GUEST) is not None and on_disk(gi.INF_GUEST) == original[gi.INF_GUEST]
      and on_disk(gi.ALSA_GUEST) == original[gi.ALSA_GUEST] and set(record['files']) == set(gi.COMPONENTS['sdl']), r.stdout[-300:] + r.stderr[-300:])
r = tool('install', disk); record = json.loads(on_disk(gi.RECORD))
check('install puts every file with the built content and records it', r.returncode == 0 and all(on_disk(g) is not None and sha(on_disk(g)) == f[1] for g, f in built.items()) and set(record['files']) == set(built), r.stdout[-300:] + r.stderr[-300:])
check('Debian\'s wine.inf and winealsa.so are kept beside ours', on_disk(gi.INF_GUEST + '.debian') == original[gi.INF_GUEST] and on_disk(gi.ALSA_GUEST + '.debian') == original[gi.ALSA_GUEST], '')
check('the new wine.inf is Debian\'s plus the winebus line', on_disk(gi.INF_GUEST).decode().replace(gi.INF_LINES, '') == original[gi.INF_GUEST].decode() and b'"DisableHidraw",0x10001,1' in on_disk(gi.INF_GUEST), '')
r2 = tool('install', disk)
check('a second install changes nothing (0 bytes)', r2.returncode == 0 and 'installed 0 file(s)' in r2.stdout and 'this install: 0 bytes' in r2.stdout, r2.stdout[-300:])
s = tool('status', disk); check('status lists every file as ok', s.returncode == 0 and s.stdout.count('  ok ') == len(built) and 'CHANGED' not in s.stdout and 'MISSING' not in s.stdout, s.stdout[-400:])
fake = WORK / 'arch/x86_64/out/desktop64.img'; fake.parent.mkdir(parents=True, exist_ok=True); fake.write_bytes(b'not a disk')
r3 = tool('install', fake); check('the launcher\'s installed disk path is refused without --i-am-the-lead (before the file is opened)', r3.returncode == 1 and 'refusing' in r3.stderr, r3.stderr[-200:])
u = tool('uninstall', disk)
check('uninstall restores Debian\'s files byte for byte and removes ours, the kept copies and the record', u.returncode == 0 and on_disk(gi.INF_GUEST) == original[gi.INF_GUEST] and on_disk(gi.ALSA_GUEST) == original[gi.ALSA_GUEST]
      and on_disk(gi.SDL_GUEST) is None and on_disk(gi.INF_GUEST + '.debian') is None and on_disk(gi.ALSA_GUEST + '.debian') is None and on_disk(gi.RECORD) is None, u.stdout[-300:] + u.stderr[-300:])
foreign = WORK / 'foreign.so'; foreign.write_bytes(b'someone else\'s libSDL2'); assert fatput.edit(['fatput', str(disk), 'put', str(foreign), gi.SDL_GUEST, 'put', str(foreign), gi.ALSA_GUEST]) == 0
r4 = tool('install', disk)
check('a libSDL2 or winealsa.so that is neither Debian\'s nor ours is not replaced', r4.returncode == 1 and 'not replaced' in r4.stderr and on_disk(gi.SDL_GUEST) == foreign.read_bytes(), r4.stderr[-300:])
disk.unlink(missing_ok=True)
print('PASS gameio_install.py (%d checks)' % passed if not failed else 'FAIL gameio_install.py: %d of %d checks failed' % (failed, passed + failed))
sys.exit(1 if failed else 0)
