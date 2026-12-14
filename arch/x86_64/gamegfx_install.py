#!/usr/bin/env python3
"""Graphics for Windows games on a NexusOS desktop disk: the Vulkan driver, DXVK, the renderer switch, the rebuilt Wine
Wayland driver.

    python -I arch/x86_64/gamegfx_install.py install DISK.img [--only vulkan,venus,dxvk,tools,glx,driver] [--cache DIR] [--i-am-the-lead]
    python -I arch/x86_64/gamegfx_install.py uninstall DISK.img [--i-am-the-lead]
    python -I arch/x86_64/gamegfx_install.py status DISK.img
    python -I arch/x86_64/gamegfx_install.py build                     # out/winegfx_user.elf (zig)
    python -I arch/x86_64/gamegfx_install.py lock [--cache DIR]        # re-resolve gamegfx-lock.json

What goes on the disk (everything pinned in gamegfx-lock.json: URL, size, SHA-256; and the SHA-256 of each file taken):
  vulkan  Mesa lavapipe, the CPU Vulkan driver: /usr/lib/x86_64-linux-gnu/libvulkan_lvp.so and its ICD file
          /usr/share/vulkan/icd.d/lvp_icd.json, from Debian trixie's mesa-vulkan-drivers. The version must be the Mesa
          the disk already has (gpu-lock.json: libegl-mesa0 / mesa-libgallium), the package is found in the Debian index
          that gpu_userland.py checks against the signed InRelease, and every library the driver needs must be on the
          disk. QEMU 9.1 on Windows has no Vulkan passthrough (Venus), so Vulkan in the guest is rendered on the CPU.
  venus   Mesa's Venus driver: Vulkan - and with it DXVK's Direct3D 8-11 and Wine's Direct3D 12 - on the host's GPU,
          when the launcher runs with --vulkan (a QEMU with Venus for Windows hosts, see docs/GAMES.md):
          /usr/lib/x86_64-linux-gnu/libvulkan_virtio.so and /usr/share/vulkan/icd.d/virtio_icd.json from Debian
          trixie-backports' mesa-vulkan-drivers (VENUS below: DXVK 3 needs VK_KHR_load_store_op_none, which the Venus
          of trixie's Mesa 25.0 does not have), and libdisplay-info.so.2, which that driver needs, when the disk has
          none. A Vulkan driver is one self-contained file, so it does not have to be the disk's Mesa version. In a
          session without Venus the driver finds no device and lavapipe is used as before.
  dxvk    the official DXVK release (github.com/doitsujin/dxvk): Direct3D 8/9/10/11 on Vulkan, as /usr/lib/dxvk/x64 and
          /usr/lib/dxvk/x32 (+ version, + /usr/share/licenses/dxvk.txt). Nothing uses it until a prefix is switched.
  tools   /usr/bin/winegfx (arch/x86_64/winegfx_user.c): "winegfx dxvk|wined3d", "winegfx app GAME.exe ...",
          "winegfx run ...", "winegfx status": which renderer Direct3D uses, per prefix, per program or for one run.
  glx     Mesa's GLX vendor library, /usr/lib/x86_64-linux-gnu/libGLX_mesa.so.0 from Debian's libglx-mesa0 (the disk's Mesa
          version): OpenGL - and with it wined3d's Direct3D - through Wine's X11 driver and Aurora's rootless Xwayland
          (rendered by Mesa's software rasterizer). The Steam client runs through that driver, and so does every Windows
          program started while it runs. Without it winex11 says "couldn't initialize OpenGL" and 3D programs draw nothing.
  driver  out/winewayland.so over the disk's (winewayland_build.py install_winewayland; Debian's file is kept as
          winewayland.so.debian). Without the rebuilt driver OpenGL, and with it wined3d, is broken (see
          winewayland_gfx.py); install refuses a disk whose driver table does not match Debian's unless "driver" is
          selected.
Needs on the disk already: Wine (wine_install.py) and the Mesa EGL/OpenGL userland (gpu_userland.py install).

Files are written in place (userland/fatput.py edit: no copy of the image), identical files are skipped, a file that
differs is only replaced when an earlier run of this installer wrote it (or with --force). /nexus/gamegfx-installed.json
records every file with its size and SHA-256; uninstall removes exactly those and the folders it made empty, and puts
Debian's winewayland.so back if "driver" was installed. The launcher's installed desktop disk
(<tree>/arch/x86_64/out/desktop64.img: the user's data) is refused unless --i-am-the-lead is given.
"""
from pathlib import Path
import argparse
import hashlib
import importlib.util
import io
import json
import re
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
OUT = HERE / 'out'
LOCK = HERE / 'gamegfx-lock.json'
RECORD = 'nexus/gamegfx-installed.json'
COMPONENTS = ('vulkan', 'dxvk', 'tools', 'driver', 'glx', 'venus')
# The Venus pin: trixie-backports' package (URL, size and SHA-256 as in that suite's signed index of 2026-12-10) and the
# one library it needs that a desktop disk may not have (Debian trixie, main).
VENUS = {'name': 'mesa-vulkan-drivers', 'suite': 'trixie-backports', 'version': '26.1.6-1~bpo13+1',
         'url': 'https://deb.debian.org/debian/pool/main/m/mesa/mesa-vulkan-drivers_26.1.6-1~bpo13+1_amd64.deb', 'bytes': 19718352,
         'sha256': 'e2d4a843b8c55ed17c1e8856805f67b553b013b6ce5f15faeec4db7d4d38ff90',
         'license': 'MIT and others (the package\'s copyright file is installed as /usr/share/licenses/mesa-vulkan-drivers-venus.txt)'}
VENUS_FILES = {'usr/lib/x86_64-linux-gnu/libvulkan_virtio.so': 'usr/lib/x86_64-linux-gnu/libvulkan_virtio.so',
               'usr/share/vulkan/icd.d/virtio_icd.json': 'usr/share/vulkan/icd.d/virtio_icd.json',
               'usr/share/licenses/mesa-vulkan-drivers-venus.txt': 'usr/share/doc/mesa-vulkan-drivers/copyright'}
VENUS_DEPS = [({'name': 'libdisplay-info2', 'suite': 'trixie', 'version': '0.2.0-2',
                'url': 'https://deb.debian.org/debian/pool/main/libd/libdisplay-info/libdisplay-info2_0.2.0-2_amd64.deb', 'bytes': 73868,
                'sha256': '961924d484d4c14b6decb76cf0e860a1e7b6c89bfc85e527d873a89faf24b846'},
               {'usr/lib/x86_64-linux-gnu/libdisplay-info.so.2': 'usr/lib/x86_64-linux-gnu/libdisplay-info.so.0.2.0',   # written only when missing
                'usr/share/licenses/libdisplay-info2.txt': 'usr/share/doc/libdisplay-info2/copyright'})]
GLX_PACKAGE = 'libglx-mesa0'
GLX_FILES = {'usr/lib/x86_64-linux-gnu/libGLX_mesa.so.0': 'usr/lib/x86_64-linux-gnu/libGLX_mesa.so.0.0.0',   # libglvnd loads it by this name
             'usr/share/licenses/libglx-mesa0.txt': 'usr/share/doc/libglx-mesa0/copyright'}
GLX_DEPS = {'libxcb-glx0': {'usr/lib/x86_64-linux-gnu/libxcb-glx.so.0': 'usr/lib/x86_64-linux-gnu/libxcb-glx.so.0.0.0'}}   # written only when missing
SNAPSHOT = 'https://snapshot.debian.org/archive/debian/20250701T000000Z/pool/'   # Debian's archive of every version
MESA_PACKAGE = 'mesa-vulkan-drivers'
MESA_FILES = {'usr/lib/x86_64-linux-gnu/libvulkan_lvp.so': 'usr/lib/x86_64-linux-gnu/libvulkan_lvp.so',
              'usr/share/vulkan/icd.d/lvp_icd.json': 'usr/share/vulkan/icd.d/lvp_icd.json',
              'usr/share/doc/mesa-vulkan-drivers/copyright': 'usr/share/licenses/mesa-vulkan-drivers.txt'}
DXVK = {'version': '3.1.1', 'url': 'https://github.com/doitsujin/dxvk/releases/download/v3.1.1/dxvk-3.1.1.tar.gz', 'bytes': 18041512,
        'sha256': '40565b4a724aadc4433fa4e010b4b23916d9b1f1baeee64e17186db94f54e608',
        'license_url': 'https://raw.githubusercontent.com/doitsujin/dxvk/v3.1.1/LICENSE', 'license_bytes': 1074,
        'license_sha256': 'a5cb1a6ded7d2d7e92d550ba28edd21be2d1d4044662b399887351023e30ce64', 'license': 'zlib/libpng'}
DXVK_DLLS = ('d3d8.dll', 'd3d9.dll', 'd3d10core.dll', 'd3d11.dll', 'dxgi.dll')
WINEWAYLAND = 'usr/lib/x86_64-linux-gnu/wine/x86_64-unix/winewayland.so'
ORIGINS = ('https://deb.debian.org/', 'https://snapshot.debian.org/', 'https://github.com/doitsujin/dxvk/', 'https://raw.githubusercontent.com/doitsujin/dxvk/')


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


nexus_paths = module('gamegfx_nexus_paths', HERE / 'nexus_paths.py')
DEFAULT_CACHE = nexus_paths.cache('gamegfx')


def sha256(data): return hashlib.sha256(data).hexdigest()


def fetch(url, size, digest, cache):
    """A pinned download: from the cache when size and SHA-256 match, else from its official origin, verified."""
    if not url.startswith(ORIGINS): raise SystemExit('unexpected origin: ' + url)
    path = Path(cache) / url.rsplit('/', 1)[1]
    if path.name == 'LICENSE': path = path.with_name('dxvk-LICENSE-' + DXVK['version'])
    if path.is_file() and path.stat().st_size == size and sha256(path.read_bytes()) == digest: return path.read_bytes()
    print('download', url, flush=True)
    request = urllib.request.Request(url, headers={'User-Agent': 'nexusos-installer'})
    with urllib.request.urlopen(request, timeout=300) as response: data = response.read(size + 1)
    if len(data) != size or sha256(data) != digest: raise SystemExit('verification failed for ' + url)
    path.parent.mkdir(parents=True, exist_ok=True); part = path.with_name(path.name + '.part'); part.write_bytes(data); part.replace(path)
    return data


def deb_members(deb):
    """{path: bytes} of the regular files in a .deb's data archive."""
    if deb[:8] != b'!<arch>\n': raise SystemExit('not a Debian package')
    offset = 8; files = {}
    while offset + 60 <= len(deb):
        header = deb[offset:offset + 60]; size = int(header[48:58]); name = header[:16].decode().strip().rstrip('/')
        if name.startswith('data.tar'):
            with tarfile.open(fileobj=io.BytesIO(deb[offset + 60:offset + 60 + size])) as archive:
                for member in archive:
                    path = member.name[2:] if member.name.startswith('./') else member.name
                    if member.isfile() and '..' not in path.split('/'): files[path] = archive.extractfile(member).read()
        offset += 60 + size + (size & 1)
    return files


# ---------------------------------------------------------------- lock
def make_lock(cache):
    gpu = module('gamegfx_gpu_userland', HERE / 'gpu_userland.py')
    packages = gpu.verified_index()   # tools/chrome-packages/debian-Packages.xz, checked against Debian's signed InRelease
    fields = packages[MESA_PACKAGE]
    on_disk = {p['name']: p['version'] for p in json.loads((HERE / 'gpu-lock.json').read_text())}
    if fields['Version'] != on_disk.get('libegl-mesa0'):
        raise SystemExit('%s %s does not match the Mesa of gpu-lock.json (%s)' % (MESA_PACKAGE, fields['Version'], on_disk.get('libegl-mesa0')))
    entry = {'name': MESA_PACKAGE, 'version': fields['Version'], 'url': gpu.MIRROR + fields['Filename'], 'bytes': int(fields['Size']), 'sha256': fields['SHA256'],
             'license': 'MIT and others (the package\'s copyright file is installed as /usr/share/licenses/mesa-vulkan-drivers.txt)'}
    members = deb_members(fetch(entry['url'], entry['bytes'], entry['sha256'], cache))
    entry['files'] = {target: {'from': source, 'bytes': len(members[source]), 'sha256': sha256(members[source])} for source, target in MESA_FILES.items()}
    dxvk = dict(DXVK); dxvk['files'] = {}
    with tarfile.open(fileobj=io.BytesIO(fetch(DXVK['url'], DXVK['bytes'], DXVK['sha256'], cache))) as archive:
        for member in archive:
            parts = member.name.split('/')
            if member.isfile() and len(parts) == 3 and parts[1] in ('x64', 'x32') and parts[2] in DXVK_DLLS:
                data = archive.extractfile(member).read(); dxvk['files']['usr/lib/dxvk/%s/%s' % (parts[1], parts[2])] = {'from': member.name, 'bytes': len(data), 'sha256': sha256(data)}
    if len(dxvk['files']) != 2 * len(DXVK_DLLS): raise SystemExit('the DXVK release lacks a DLL: %s' % sorted(dxvk['files']))
    fetch(DXVK['license_url'], DXVK['license_bytes'], DXVK['license_sha256'], cache)
    index = (ROOT / 'tools/chrome-packages/debian-Packages.xz').read_bytes()
    lock = {'format': 1, 'debian': {'suite': 'trixie', 'index': 'tools/chrome-packages/debian-Packages.xz', 'index_bytes': len(index), 'index_sha256': sha256(index),
                                    'packages': [entry]}, 'dxvk': dxvk}
    lock['glx'] = glx_lock(cache, entry['version'])
    lock['venus'] = venus_lock(cache)
    LOCK.write_text(json.dumps(lock, indent=1) + '\n', newline='\n')
    print('wrote', LOCK, ':', MESA_PACKAGE, entry['version'], '+ DXVK', DXVK['version'], '+', GLX_PACKAGE)


def glx_lock(cache, mesa_version):
    """The libglx-mesa0 pin: the entry of apps-lock.json (the same Debian trixie Mesa as the disk's), its files hashed."""
    pin = next(e for e in json.loads((HERE / 'apps-lock.json').read_text()) if e.get('name') == GLX_PACKAGE)
    if pin['version'] != mesa_version: raise SystemExit('%s %s in apps-lock.json is not the Mesa %s' % (GLX_PACKAGE, pin['version'], mesa_version))
    entry = {'name': GLX_PACKAGE, 'version': pin['version'], 'url': pin['url'], 'snapshot': SNAPSHOT + pin['url'].split('/pool/', 1)[1],
             'bytes': int(pin['bytes']), 'sha256': pin['sha256'], 'license': 'MIT (the package\'s copyright file is installed as /usr/share/licenses/libglx-mesa0.txt)'}
    members = deb_members(fetch_pinned(entry, cache))
    entry['files'] = {target: {'from': source, 'bytes': len(members[source]), 'sha256': sha256(members[source])} for target, source in GLX_FILES.items()}
    entry['deps'] = []
    for name, files in GLX_DEPS.items():
        pin = next(e for e in json.loads((HERE / 'apps-lock.json').read_text()) if e.get('name') == name)
        dep = {'name': name, 'version': pin['version'], 'url': pin['url'], 'snapshot': SNAPSHOT + pin['url'].split('/pool/', 1)[1], 'bytes': int(pin['bytes']), 'sha256': pin['sha256']}
        members = deb_members(fetch_pinned(dep, cache))
        dep['files'] = {target: {'from': source, 'bytes': len(members[source]), 'sha256': sha256(members[source])} for target, source in files.items()}
        entry['deps'].append(dep)
    return entry


def venus_lock(cache):
    """The Venus pin (VENUS, VENUS_DEPS) with the files taken from each package hashed."""
    entry = dict(VENUS); members = deb_members(fetch_pinned(entry, cache))
    entry['files'] = {target: {'from': source, 'bytes': len(members[source]), 'sha256': sha256(members[source])} for target, source in VENUS_FILES.items()}
    entry['deps'] = []
    for pin, files in VENUS_DEPS:
        dep = dict(pin); members = deb_members(fetch_pinned(dep, cache))
        dep['files'] = {target: {'from': source, 'bytes': len(members[source]), 'sha256': sha256(members[source])} for target, source in files.items()}
        entry['deps'].append(dep)
    return entry


def fetch_pinned(entry, cache):
    """A Debian package by its pin: the pool first, Debian's snapshot archive when the pool has moved on to a newer version."""
    try: return fetch(entry['url'], entry['bytes'], entry['sha256'], cache)
    except (OSError, SystemExit) as error:
        if not entry.get('snapshot'): raise
        print('  %s: %s - trying snapshot.debian.org' % (entry['url'], error), flush=True)
        return fetch(entry['snapshot'], entry['bytes'], entry['sha256'], cache)


# ---------------------------------------------------------------- the disk (FAT32, through userland/fatput.py)
class Disk:
    def __init__(self, path):
        self.path = Path(path).resolve(); self.fatput = module('gamegfx_fatput', ROOT / 'userland/fatput.py')

    def _open(self): return self.fatput.Fat32(str(self.path), readonly=True)

    def read(self, name):
        """The file's bytes, or None when it (or a folder on the way) does not exist."""
        fs = self._open()
        try:
            directory = fs.rootc; parts = name.split('/')
            for part in parts[:-1]:
                hit = fs.find_name(directory, part)
                if not hit or not hit[2][11] & 0x10: return None
                directory = int.from_bytes(hit[2][20:22], 'little') << 16 | int.from_bytes(hit[2][26:28], 'little')
            hit = fs.find_name(directory, parts[-1])
            if not hit or hit[2][11] & 0x10: return None
            record = hit[2]
            return fs.read_chain(int.from_bytes(record[20:22], 'little') << 16 | int.from_bytes(record[26:28], 'little'), int.from_bytes(record[28:32], 'little'))
        finally: fs.close()

    def names(self, folder):
        """Lower-case names in a folder (empty when it does not exist)."""
        fs = self._open()
        try:
            directory = fs.rootc
            for part in folder.split('/'):
                hit = fs.find_name(directory, part)
                if not hit or not hit[2][11] & 0x10: return set()
                directory = int.from_bytes(hit[2][20:22], 'little') << 16 | int.from_bytes(hit[2][26:28], 'little')
            return {entry[0].lower() for entry in fs.named_entries(directory) if entry[0] not in ('.', '..')}
        finally: fs.close()

    def free_bytes(self):
        fs = self._open()
        try: return sum(1 for c in range(2, fs.nclusters + 2) if fs.fat_get(c) == 0) * fs.cl_bytes, fs.cl_bytes
        finally: fs.close()

    def edit(self, commands):
        if commands and self.fatput.edit(['fatput', str(self.path), *commands]) != 0: raise SystemExit('fatput failed')


def guard(disk, lead):
    if nexus_paths.is_user_disk(disk) and not lead:
        raise SystemExit('refusing %s: that is the launcher\'s installed desktop disk with the user\'s data (the lead installs there, with --i-am-the-lead)' % disk)
    if not Path(disk).is_file(): raise SystemExit('no such disk image: %s' % disk)


def load_record(disk):
    data = disk.read(RECORD)
    try: return json.loads(data) if data else {'format': 1, 'components': [], 'files': {}}
    except ValueError: raise SystemExit('/%s on the disk is not valid JSON' % RECORD)


def needed_libraries(data):
    with tempfile.NamedTemporaryFile(suffix='.so', delete=False) as f: f.write(data); name = f.name
    try: text = subprocess.check_output([str(ROOT / 'tools/i686-elf/bin/i686-elf-readelf.exe'), '-d', name], text=True)
    finally: Path(name).unlink(missing_ok=True)
    return re.findall(r'Shared library: \[(.*?)\]', text)


# ---------------------------------------------------------------- build
def build():
    compiler = module('gamegfx_build', HERE / 'build.py'); target = OUT / 'winegfx_user.elf'
    compiler.run(compiler.compiler(), 'cc', '-target', 'x86_64-linux-gnu.2.36', '-O2', '-fPIE', '-pie', '-Wall', '-Wextra', '-Werror', HERE / 'winegfx_user.c', '-o', target)
    print('BUILD winegfx', target.stat().st_size, 'bytes', flush=True)
    return target


# ---------------------------------------------------------------- install / uninstall / status
def plan(components, cache):
    """{disk path: (bytes, component)} of everything the selected components put on a disk, each verified against the lock."""
    lock = json.loads(LOCK.read_text()); files = {}
    if 'vulkan' in components:
        entry = lock['debian']['packages'][0]; members = deb_members(fetch(entry['url'], entry['bytes'], entry['sha256'], cache))
        for target, pin in entry['files'].items():
            data = members.get(pin['from'])
            if data is None or len(data) != pin['bytes'] or sha256(data) != pin['sha256']: raise SystemExit('%s in %s does not match the lock' % (pin['from'], entry['name']))
            files[target] = (data, 'vulkan')
    if 'dxvk' in components:
        dxvk = lock['dxvk']
        with tarfile.open(fileobj=io.BytesIO(fetch(dxvk['url'], dxvk['bytes'], dxvk['sha256'], cache))) as archive:
            members = {m.name: archive.extractfile(m).read() for m in archive if m.isfile()}
        for target, pin in dxvk['files'].items():
            data = members.get(pin['from'])
            if data is None or len(data) != pin['bytes'] or sha256(data) != pin['sha256']: raise SystemExit('%s of the DXVK release does not match the lock' % pin['from'])
            files[target] = (data, 'dxvk')
        files['usr/lib/dxvk/version'] = ((dxvk['version'] + '\n').encode(), 'dxvk')
        notice = ('DXVK %s, %s\nLicence: %s\n\n' % (dxvk['version'], dxvk['url'], dxvk['license'])).encode()
        files['usr/share/licenses/dxvk.txt'] = (notice + fetch(dxvk['license_url'], dxvk['license_bytes'], dxvk['license_sha256'], cache), 'dxvk')
    if 'glx' in components:
        if 'glx' not in lock: raise SystemExit('gamegfx-lock.json has no "glx" pin (gamegfx_install.py lock)')
        entry = lock['glx']; members = deb_members(fetch_pinned(entry, cache))
        for target, pin in entry['files'].items():
            data = members.get(pin['from'])
            if data is None or len(data) != pin['bytes'] or sha256(data) != pin['sha256']: raise SystemExit('%s in %s does not match the lock' % (pin['from'], entry['name']))
            files[target] = (data, 'glx')
        for dep in entry.get('deps', []):
            members = deb_members(fetch_pinned(dep, cache))
            for target, pin in dep['files'].items():
                data = members.get(pin['from'])
                if data is None or len(data) != pin['bytes'] or sha256(data) != pin['sha256']: raise SystemExit('%s in %s does not match the lock' % (pin['from'], dep['name']))
                files[target] = (data, 'glx-dep')
    if 'venus' in components:
        if 'venus' not in lock: raise SystemExit('gamegfx-lock.json has no "venus" pin (gamegfx_install.py lock)')
        entry = lock['venus']
        for package, component in [(entry, 'venus'), *((dep, 'venus-dep') for dep in entry.get('deps', []))]:
            members = deb_members(fetch_pinned(package, cache))
            for target, pin in package['files'].items():
                data = members.get(pin['from'])
                if data is None or len(data) != pin['bytes'] or sha256(data) != pin['sha256']: raise SystemExit('%s in %s does not match the lock' % (pin['from'], package['name']))
                files[target] = (data, component)
    if 'tools' in components:
        tool = OUT / 'winegfx_user.elf'
        if not tool.is_file() or tool.stat().st_mtime < (HERE / 'winegfx_user.c').stat().st_mtime: build()
        files['usr/bin/winegfx'] = (tool.read_bytes(), 'tools')
    return files


def check_prerequisites(disk, files, components):
    libraries = disk.names('usr/lib/x86_64-linux-gnu')
    if not disk.names('usr/lib/x86_64-linux-gnu/wine/x86_64-unix'): raise SystemExit('no Wine on this disk: arch/x86_64/wine_install.py first')
    if 'libegl.so.1' not in libraries: raise SystemExit('no Mesa EGL/OpenGL userland on this disk: arch/x86_64/gpu_userland.py install first')
    if 'vulkan' in components:
        if 'libvulkan.so.1' not in libraries: raise SystemExit('no Vulkan loader (libvulkan.so.1) on this disk: it comes with Chrome\'s libraries (chrome.py)')
        missing = [n for n in needed_libraries(files['usr/lib/x86_64-linux-gnu/libvulkan_lvp.so'][0]) if n.lower() not in libraries]
        if missing: raise SystemExit('libvulkan_lvp.so needs %s, not on this disk' % ', '.join(missing))
    if 'venus' in components:   # every library the driver needs: on the disk, or brought along
        if 'libvulkan.so.1' not in libraries: raise SystemExit('no Vulkan loader (libvulkan.so.1) on this disk: it comes with Chrome\'s libraries (chrome.py)')
        brought = {t.rsplit('/', 1)[1].lower() for t, (_, c) in files.items() if c == 'venus-dep'}
        missing = [n for n in needed_libraries(files['usr/lib/x86_64-linux-gnu/libvulkan_virtio.so'][0]) if n.lower() not in libraries | brought]
        if missing: raise SystemExit('libvulkan_virtio.so needs %s, not on this disk' % ', '.join(missing))
    if 'glx' in components:   # the disk's Mesa must be the pinned one (libGLX_mesa loads its gallium driver), and X11 must be there
        version = json.loads(LOCK.read_text())['glx']['version']
        if ('libgallium-%s.so' % version).lower() not in libraries: raise SystemExit('the disk\'s Mesa is not %s (no libgallium-%s.so): gpu_userland.py install' % (version, version))
        brought = {t.rsplit('/', 1)[1].lower() for t, (_, c) in files.items() if c == 'glx-dep'}
        missing = [n for n in needed_libraries(files['usr/lib/x86_64-linux-gnu/libGLX_mesa.so.0'][0]) if n.lower() not in libraries | brought]
        if missing: raise SystemExit('libGLX_mesa.so.0 needs %s, not on this disk' % ', '.join(missing))
        if 'xwayland' not in disk.names('usr/bin'): print('note: no /usr/bin/Xwayland on this disk (wine_install.py --only xwayland): GLX has no X server to use yet', flush=True)
    if 'driver' not in components:   # the driver on the disk must have Debian's OpenGL table (winewayland_gfx.py)
        gfx = module('gamegfx_winewayland_gfx', HERE / 'winewayland_gfx.py')
        ours, debian = disk.read(WINEWAYLAND), disk.read(WINEWAYLAND + '.debian')
        if ours is None: raise SystemExit('no winewayland.so on this disk')
        with tempfile.TemporaryDirectory() as work:
            (Path(work) / 'a.so').write_bytes(ours); slot = gfx.wgl_layout(Path(work) / 'a.so')[1]; wanted = slot
            if debian is not None: (Path(work) / 'b.so').write_bytes(debian); wanted = gfx.wgl_layout(Path(work) / 'b.so')[1]
        if slot != wanted:
            raise SystemExit('the disk\'s winewayland.so has its WGL entries at member %d, Debian\'s opengl32 expects %d: OpenGL and wined3d are broken with it. '
                             'Build the driver (winewayland_build.py build) and install with --only ...,driver' % (slot, wanted))


def install(path, components, cache, lead, force):
    guard(path, lead); disk = Disk(path); record = load_record(disk)
    files = plan(components, cache); check_prerequisites(disk, files, components)
    free_before, cluster = disk.free_bytes(); commands = []; added = 0; written = skipped = 0
    with tempfile.TemporaryDirectory() as work:
        for index, (target, (data, component)) in enumerate(sorted(files.items())):
            current = disk.read(target)
            if component.endswith('-dep') and current is not None and target not in record['files']: skipped += 1; continue   # the disk's own library stays
            if component == 'glx' and current is not None and target not in record['files'] and current[:4] != b'\x7fELF' and len(current) < 256:
                linked = disk.read(target.rsplit('/', 1)[0] + '/' + current.decode('latin-1').strip())   # a NexusOS FAT symlink (apps_install.py)
                if linked == data: skipped += 1; continue   # the same library is already there (e.g. installed with VS Code)
            if current == data: skipped += 1
            else:
                if current is not None and target not in record['files'] and not force:
                    raise SystemExit('/%s exists with other contents and was not written by this installer (use --force to replace it)' % target)
                host = Path(work) / ('%03d' % index); host.write_bytes(data); commands += ['put', str(host), target]; written += 1
                added += -(-len(data) // cluster) * cluster - (-(-len(current) // cluster) * cluster if current is not None else 0)
            record['files'][target] = {'bytes': len(data), 'sha256': sha256(data), 'component': component}
        record['components'] = sorted(set(record.get('components', [])) | (set(components) - {'driver'}))
        lock = json.loads(LOCK.read_text())
        record['mesa'] = lock['debian']['packages'][0]['version']; record['dxvk'] = lock['dxvk']['version']
        if 'venus' in components: record['venus'] = lock['venus']['version']
        disk.edit(commands)
        if 'driver' in components:
            ww = module('gamegfx_winewayland_build', HERE / 'winewayland_build.py'); ww.install_winewayland(disk.path)
            record['driver'] = json.loads((OUT / 'winewayland.json').read_text())['sha256']
        host = Path(work) / 'record.json'; host.write_text(json.dumps(record, indent=1, sort_keys=True) + '\n', newline='\n')
        disk.edit(['put', str(host), RECORD])
    free_after, _ = disk.free_bytes()
    print('PASS gamegfx %s on %s: %d files written, %d already there; %.1f MiB added (free space %.1f -> %.1f MiB)' %
          ('+'.join(c for c in COMPONENTS if c in components), disk.path, written, skipped, (free_before - free_after) / 1048576, free_before / 1048576, free_after / 1048576), flush=True)
    return added


def uninstall(path, lead):
    guard(path, lead); disk = Disk(path); record = load_record(disk)
    if not record['files'] and not record.get('driver'): print('nothing of gamegfx is recorded on', disk.path); return
    free_before, _ = disk.free_bytes(); commands = []
    for target, pin in sorted(record['files'].items()):
        current = disk.read(target)
        if current is None: continue
        if sha256(current) != pin['sha256']: print('kept /%s: changed since it was installed' % target); continue
        commands += ['rm', target]
    disk.edit(commands)
    folders = sorted({'/'.join(t.split('/')[:n]) for t in record['files'] for n in range(1, len(t.split('/')))}, key=len, reverse=True)
    for folder in folders:   # only folders this installer may have made, and only when empty
        if folder.startswith(('usr/lib/dxvk', 'usr/share/vulkan')) and not disk.names(folder) and disk.read(folder) is None:
            parent, _, leaf = folder.rpartition('/')
            if leaf.lower() in disk.names(parent): disk.edit(['rmdir', folder])
    if record.get('driver'):   # Debian's driver back (kept by winewayland_build.py as winewayland.so.debian)
        debian = disk.read(WINEWAYLAND + '.debian')
        if debian is None: print('kept the rebuilt winewayland.so: no winewayland.so.debian on the disk')
        else:
            with tempfile.TemporaryDirectory() as work:
                host = Path(work) / 'winewayland.so'; host.write_bytes(debian); disk.edit(['put', str(host), WINEWAYLAND, 'rm', WINEWAYLAND + '.debian'])
    disk.edit(['rm', RECORD])
    free_after, _ = disk.free_bytes()
    print('PASS gamegfx removed from %s: %d files, %.1f MiB freed' % (disk.path, len(commands) // 2, (free_after - free_before) / 1048576), flush=True)


def status(path):
    disk = Disk(path); record = load_record(disk); bad = 0
    print('disk', disk.path); print('components:', ', '.join(record.get('components', [])) or 'none', '| Mesa', record.get('mesa', '-'), '| DXVK', record.get('dxvk', '-'), '| Venus', record.get('venus', '-'),
                                    '| driver', (record.get('driver') or '-')[:16])
    for target, pin in sorted(record['files'].items()):
        current = disk.read(target); ok = current is not None and sha256(current) == pin['sha256']; bad += not ok
        print('  %-7s %10d  /%s%s' % (pin['component'], pin['bytes'], target, '' if ok else '   MISSING' if current is None else '   CHANGED'))
    print('total %.1f MiB in %d files%s' % (sum(p['bytes'] for p in record['files'].values()) / 1048576, len(record['files']), ', %d not as installed' % bad if bad else ''))
    return 1 if bad else 0


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('action', choices=('install', 'uninstall', 'status', 'build', 'lock')); ap.add_argument('disk', nargs='?')
    ap.add_argument('--only', default='vulkan,venus,dxvk,tools,glx'); ap.add_argument('--cache', default=str(DEFAULT_CACHE))
    ap.add_argument('--i-am-the-lead', action='store_true'); ap.add_argument('--force', action='store_true')
    a = ap.parse_args()
    if a.action == 'build': build()
    elif a.action == 'lock': make_lock(Path(a.cache))
    else:
        if not a.disk: ap.error(a.action + ' needs the disk image')
        if a.action == 'status': sys.exit(status(a.disk))
        if a.action == 'uninstall': uninstall(a.disk, a.i_am_the_lead)
        else:
            chosen = [c for c in a.only.split(',') if c]
            if not chosen or any(c not in COMPONENTS for c in chosen): ap.error('--only takes ' + ','.join(COMPONENTS))
            install(a.disk, chosen, Path(a.cache), a.i_am_the_lead, a.force)
