"""The games graphics installer (arch/x86_64/gamegfx_install.py) on a small disk of its own: no VM.

    python -I tests/test_wine_gfx_install.py WORK --disk PREPARED.img [--cache DIR] [--old-driver FILE]

PREPARED.img (read only): a desktop disk with Wine and the Mesa userland; the names of its libraries and its Wayland
driver are taken from it. WORK/gamegfx-test.img is a fresh 320 MiB FAT32 disk (MBR partition, 4 KiB clusters) with
those names (as one-byte files) and Debian's driver; everything the installer does is done to that image, through its
command line. --cache: the installer's pinned downloads (default: its own cache; they are fetched when missing).
--old-driver: a rebuilt winewayland.so with the wrong OpenGL table (the one built before the games round), to see the
installer refuse it; without it that check is skipped.
Checked: the user's disk is refused by its path (a stand-in file of that shape), a disk without the Mesa userland is
refused, a file in the way that the installer did not write is not replaced (but with --force), install writes exactly
the files of gamegfx-lock.json (size, SHA-256) and its record, a second install writes nothing, status notices a
changed file, uninstall removes what was installed and nothing else (a changed file is kept), the free space returns,
the driver component replaces the driver and uninstall puts Debian's back, the file system is clean afterwards."""
from pathlib import Path
import argparse, hashlib, importlib.util, json, struct, subprocess, sys

ROOT = Path(__file__).resolve().parents[1]
HERE = ROOT / 'arch/x86_64'; OUT = HERE / 'out'


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path); module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module); return module


fatput = load('gi_fatput', ROOT / 'userland/fatput.py'); fatimage = load('gi_fatimage', ROOT / 'tests/fatimage.py')
nexus_paths = load('gi_paths', HERE / 'nexus_paths.py')
ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path); ap.add_argument('--disk', type=Path, required=True); ap.add_argument('--cache', default='')
ap.add_argument('--old-driver', type=Path)
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
nexus_paths.refuse_user_disk(args.disk, 'source disk')
LIBS = 'usr/lib/x86_64-linux-gnu'; DRIVER = LIBS + '/wine/x86_64-unix/winewayland.so'; RECORD = 'nexus/gamegfx-installed.json'
results = []; skipped = []


def check(ok, what, detail=''):
    results.append(bool(ok)); print(('PASS ' if ok else 'FAIL ') + what + ('' if ok or not detail else '\n     ' + str(detail)[-1500:]), flush=True)
    return bool(ok)


def sha(data): return hashlib.sha256(data).hexdigest()


def read(disk, name):
    """A file's bytes on a FAT disk, or None."""
    fs = fatput.Fat32(str(disk), readonly=True)
    try:
        directory = fs.rootc; parts = name.split('/')
        for part in parts[:-1]:
            hit = fs.find_name(directory, part)
            if not hit or not hit[2][11] & 0x10: return None
            directory = int.from_bytes(hit[2][20:22], 'little') << 16 | int.from_bytes(hit[2][26:28], 'little')
        hit = fs.find_name(directory, parts[-1])
        if not hit or hit[2][11] & 0x10: return None
        return fs.read_chain(int.from_bytes(hit[2][20:22], 'little') << 16 | int.from_bytes(hit[2][26:28], 'little'), int.from_bytes(hit[2][28:32], 'little'))
    finally: fs.close()


def names(disk, folder):
    """The names in a folder of a FAT disk, or None when there is no such folder."""
    fs = fatput.Fat32(str(disk), readonly=True)
    try:
        directory = fs.rootc
        for part in folder.split('/'):
            hit = fs.find_name(directory, part)
            if not hit or not hit[2][11] & 0x10: return None
            directory = int.from_bytes(hit[2][20:22], 'little') << 16 | int.from_bytes(hit[2][26:28], 'little')
        return sorted(entry[0] for entry in fs.named_entries(directory) if entry[0] not in ('.', '..'))
    finally: fs.close()


def free_clusters(disk):
    fs = fatput.Fat32(str(disk), readonly=True)
    try: return sum(1 for c in range(2, fs.nclusters + 2) if fs.fat_get(c) == 0)
    finally: fs.close()


def put(disk, data, name):
    host = WORK / 'put.tmp'; host.write_bytes(data)
    assert fatput.edit(['fatput', str(disk), 'put', str(host), name]) == 0
    host.unlink()


def installer(*arguments):
    """(exit status, output) of gamegfx_install.py with these arguments."""
    command = [sys.executable, '-I', str(HERE / 'gamegfx_install.py'), *map(str, arguments)]
    if args.cache and arguments[0] in ('install', 'lock'): command += ['--cache', args.cache]
    done = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, errors='replace')
    return done.returncode, (done.stdout + done.stderr).strip()


# ---- the test disk
entries = fatput.Fat32(str(args.disk), readonly=True)
try:
    directory = entries.lookup_dir(LIBS.split('/')); library_names = [e[0] for e in entries.named_entries(directory) if e[0] not in ('.', '..') and not e[3][11] & 0x10]
finally: entries.close()
library_names = [n for n in library_names if n.casefold() != 'libvulkan_lvp.so']   # a source disk that has the games graphics already
debian = read(args.disk, DRIVER + '.debian') or read(args.disk, DRIVER)
check(len(library_names) > 100 and debian, 'the source disk has the libraries (%d names) and a Wayland driver' % len(library_names))
vol = fatimage.FatImage.create(320 << 20, 32, 'GAMEGFX', cluster_sectors=8)
for folder in ('home/nexus', 'nexus', 'usr/bin', LIBS + '/wine/x86_64-unix', 'usr/share'): vol.mkdir(folder)
vol.put(DRIVER, debian); raw = vol.finish()
mbr = bytearray(512); struct.pack_into('<B3sB3sII', mbr, 446, 0, b'\0\x02\0', 0x0C, b'\xfe\xff\xff', 32768, len(raw) // 512); mbr[510:512] = b'\x55\xaa'
disk = WORK / 'gamegfx-test.img'; disk.unlink(missing_ok=True)
with open(disk, 'wb') as f:
    f.write(mbr); f.seek(32768 * 512); f.write(raw)
del raw, vol
one = WORK / 'one-byte'; one.write_bytes(b'\n'); commands = ['fatput', str(disk)]   # a name is all the installer asks of the libraries
for name in library_names:
    if name.casefold() != 'libegl.so.1': commands += ['put', str(one), LIBS + '/' + name]
assert fatput.edit(commands) == 0
one.unlink()
lock = json.loads((HERE / 'gamegfx-lock.json').read_text())
wanted = {**lock['debian']['packages'][0]['files'], **lock['dxvk']['files']}   # target -> {bytes, sha256}

# ---- refusals
fake = WORK / 'standin/arch/x86_64/out/desktop64.img'; fake.parent.mkdir(parents=True, exist_ok=True); fake.write_bytes(b'not a disk: a stand-in with the path shape of the launcher\'s desktop disk\n')
before = sha(fake.read_bytes())
for action in ('install', 'uninstall'):
    code, text = installer(action, fake)
    check(code != 0 and 'refusing' in text and sha(fake.read_bytes()) == before, '%s refuses a disk at <tree>/arch/x86_64/out/desktop64.img (the user\'s) and leaves it alone' % action, text)
code, text = installer('install', disk)
check(code != 0 and 'gpu_userland' in text and read(disk, RECORD) is None, 'install refuses a disk without the Mesa EGL/OpenGL userland', text)
put(disk, b'\n', LIBS + '/libEGL.so.1')
put(disk, b'somebody else\'s file\n', 'usr/lib/dxvk/version')
code, text = installer('install', disk)
check(code != 0 and 'not written by this installer' in text and read(disk, RECORD) is None and read(disk, 'usr/lib/dxvk/version') == b'somebody else\'s file\n',
      'install does not replace a file it did not write (and writes nothing else)', text)
free_start = free_clusters(disk)

# ---- install
code, text = installer('install', disk, '--force')
check(code == 0 and 'PASS gamegfx' in text, 'install --force replaces it and installs (%s)' % text.splitlines()[-1][:150], text)
bad = [t for t, pin in wanted.items() if (lambda d: d is None or len(d) != pin['bytes'] or sha(d) != pin['sha256'])(read(disk, t))]
check(not bad, 'every file of gamegfx-lock.json is on the disk with its size and SHA-256 (%d files)' % len(wanted), bad)
record = json.loads(read(disk, RECORD) or b'{}')
check(set(wanted) <= set(record.get('files', {})) and 'usr/bin/winegfx' in record.get('files', {}) and record.get('components') == ['dxvk', 'tools', 'vulkan'],
      'the record /%s lists them (%d files, components %s)' % (RECORD, len(record.get('files', {})), record.get('components')), record)
tool = read(disk, 'usr/bin/winegfx')
check(tool is not None and tool[:4] == b'\x7fELF' and tool == (OUT / 'winegfx_user.elf').read_bytes(), '/usr/bin/winegfx is the tree\'s build', '')
check((read(disk, 'usr/lib/dxvk/version') or b'').strip() == lock['dxvk']['version'].encode() and lock['dxvk']['license'].encode() in (read(disk, 'usr/share/licenses/dxvk.txt') or b'') and
      read(disk, 'usr/share/licenses/mesa-vulkan-drivers.txt'), 'the DXVK version file and both licence texts are there', '')
code, text = installer('status', disk)
total = sum(p['bytes'] for p in record.get('files', {}).values())
check(code == 0 and 'total %.1f MiB in %d files' % (total / 1048576, len(record.get('files', {}))) in text, 'status: everything as installed (%s)' % text.splitlines()[-1], text)
result = {'installed_bytes': total, 'installed_files': len(record.get('files', {})), 'clusters_used': free_start - free_clusters(disk)}
free_installed = free_clusters(disk)
code, text = installer('install', disk)
check(code == 0 and ' 0 files written' in text and free_clusters(disk) == free_installed, 'a second install writes nothing (%s)' % text.splitlines()[-1][:120], text)

# ---- a changed file, uninstall
put(disk, b'changed by the user\n', 'usr/lib/dxvk/x64/d3d9.dll')
code, text = installer('status', disk)
check(code == 1 and 'd3d9.dll   CHANGED' in text, 'status notices a changed file (exit 1)', text)
keep = {name: read(disk, LIBS + '/' + name) for name in library_names[:5]}
code, text = installer('uninstall', disk)
gone = [t for t in record.get('files', {}) if t != 'usr/lib/dxvk/x64/d3d9.dll' and read(disk, t) is not None]
check(code == 0 and not gone and read(disk, RECORD) is None, 'uninstall removes every installed file and the record', text + '\nstill there: %s' % gone)
check(read(disk, 'usr/lib/dxvk/x64/d3d9.dll') == b'changed by the user\n' and 'kept /usr/lib/dxvk/x64/d3d9.dll' in text, 'uninstall keeps the file that was changed since', text)
check(all(read(disk, LIBS + '/' + name) == data for name, data in keep.items()) and read(disk, DRIVER) == debian and names(disk, LIBS) is not None and
      {n.casefold() for n in names(disk, LIBS)} == {n.casefold() for n in library_names} | {'libegl.so.1', 'wine'},
      'nothing else on the disk was touched (libraries, the driver)', sorted({n.casefold() for n in names(disk, LIBS)} ^ ({n.casefold() for n in library_names} | {'libegl.so.1', 'wine'})))
assert fatput.edit(['fatput', str(disk), 'rm', 'usr/lib/dxvk/x64/d3d9.dll', 'rmdir', 'usr/lib/dxvk/x64', 'rmdir', 'usr/lib/dxvk']) == 0
check(names(disk, 'usr/lib/dxvk') is None and names(disk, 'usr/share/vulkan') is None, 'the folders the installer made are gone (/usr/lib/dxvk after its changed file, /usr/share/vulkan)', '')
check(free_clusters(disk) >= free_start, 'the free space is back (%d clusters before, %d after)' % (free_start, free_clusters(disk)), '')
code, text = installer('uninstall', disk)
check(code == 0 and 'nothing of gamegfx is recorded' in text, 'a second uninstall has nothing to do', text)

# ---- the driver component
built = OUT / 'winewayland.so'; info = OUT / 'winewayland.json'
if built.is_file() and info.is_file() and json.loads(info.read_text()).get('debian_sha256') == sha(debian):
    if args.old_driver:   # as on the desk disk before the games round: a rebuilt driver, Debian's beside it
        put(disk, debian, DRIVER + '.debian'); put(disk, args.old_driver.read_bytes(), DRIVER)
        code, text = installer('install', disk)
        check(code != 0 and 'WGL entries' in text and read(disk, RECORD) is None, 'install refuses a disk whose rebuilt driver has the wrong OpenGL table', text)
    else: skipped.append('the wrong-table driver (no --old-driver)')
    code, text = installer('install', disk, '--only', 'vulkan,dxvk,tools,driver')
    check(code == 0 and read(disk, DRIVER) == built.read_bytes() and read(disk, DRIVER + '.debian') == debian, 'install --only ...,driver: the tree\'s driver is on the disk, Debian\'s kept beside it', text)
    code, text = installer('uninstall', disk)
    check(code == 0 and read(disk, DRIVER) == debian and read(disk, DRIVER + '.debian') is None and read(disk, RECORD) is None, 'uninstall puts Debian\'s driver back', text)
else: skipped.append('the driver component (no out/winewayland.so built against this disk\'s Debian driver)')

done = subprocess.run([sys.executable, '-I', str(ROOT / 'userland/fatfsck.py'), str(disk), '-n'], capture_output=True, text=True, errors='replace')
# userland/fatput.py does not maintain the FSInfo free-cluster hint (the kernel's boot check corrects it): not a fault here
problems = [line.strip() for line in done.stdout.splitlines() if line.startswith('   ') and not line.strip().startswith('FSInfo free count')]
summary = next((line for line in done.stdout.splitlines() if 'clusters referenced' in line), '')
check(not problems and ' 0 lost ' in summary, 'the file system is consistent afterwards (fatfsck -n: no lost or crossed chains, no bad entries)', (done.stdout + done.stderr)[-800:])
result.update(passed=all(results), checks=len(results), failed=results.count(False), skipped=skipped)
(WORK / 'result.json').write_text(json.dumps(result, indent=1) + '\n')
disk.unlink(missing_ok=True); (WORK / 'debian.so').unlink(missing_ok=True)
for item in skipped: print('SKIP', item)
print(('PASS' if all(results) else 'FAIL') + ' games graphics installer: %d checks, %d failed; %.1f MiB in %d files' %
      (len(results), results.count(False), result['installed_bytes'] / 1048576, result['installed_files']))
sys.exit(0 if all(results) else 1)
