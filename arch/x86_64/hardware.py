"""Assemble a diskless Aurora guest with upstream Linux drivers. No host device access."""
import argparse
import concurrent.futures
import gzip
import hashlib
import importlib.util
import io
import json
import lzma
from pathlib import Path
import re
import stat
import subprocess
import tarfile
_debmirror_spec = importlib.util.spec_from_file_location('debmirror', Path(__file__).resolve().parent / 'debmirror.py')
debmirror = importlib.util.module_from_spec(_debmirror_spec); _debmirror_spec.loader.exec_module(debmirror)   # Debian's mirror, then its archive

HERE = Path(__file__).resolve().parent
PACKAGES = json.loads((HERE / 'hardware-packages.json').read_text())


def download(name, cache):
    meta = PACKAGES[name]
    target = cache / (name + '.deb')
    if target.is_file():
        data = target.read_bytes()
    else:
        with debmirror.open('https://deb.debian.org/debian/' + meta['file'], timeout=240) as response:
            data = response.read(meta['size'] + 1)
    if len(data) != meta['size'] or hashlib.sha256(data).hexdigest() != meta['sha256']:
        raise ValueError(f'Bad package {name} in {cache}')
    if not target.exists():
        target.write_bytes(data)
    return data


def members(data):
    start = data.index(b'data.tar.') + 60
    with tarfile.open(fileobj=io.BytesIO(data[start:]), mode='r|*') as tar:
        for entry in tar:
            name = entry.name.removeprefix('./')
            if name.startswith('/') or '..' in name.split('/'):
                raise ValueError(name)
            if entry.isreg() or entry.issym():
                yield name, entry, tar


class Ramdisk:
    def __init__(self):
        self.entries = {}

    def add(self, path, data=b'', mode=stat.S_IFREG | 0o755):
        parent = path.rpartition('/')[0]
        if parent and parent not in self.entries:
            self.add(parent, mode=stat.S_IFDIR | 0o755)
        self.entries[path] = mode, data

    def link(self, path, target):
        self.add(path, target.encode(), stat.S_IFLNK | 0o777)

    def write(self, destination):
        with gzip.open(destination, 'wb', compresslevel=2) as stream:
            def block(data):
                stream.write(data)
                stream.write(bytes(-len(data) % 4))
            for index, name in enumerate([*self.entries, 'TRAILER!!!'], 1):
                mode, data = self.entries.get(name, (0, b''))
                raw = name.encode() + b'\0'
                fields = (index, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(raw), 0)
                block(b'070701' + ''.join(f'{v:08x}' for v in fields).encode() + raw)
                block(data)


def modules(disk, objects):
    # Derive load order from the module metadata for this exact kernel build.
    loaded = set()
    lines = []

    def include(key):
        key = key.replace('-', '_')
        if key in loaded:
            return
        loaded.add(key)
        raw = lzma.decompress(objects[key])
        match = re.search(rb'\0depends=([^\0]*)', raw)
        if not match:
            raise ValueError('Missing dependency metadata for ' + key)
        for dep in match[1].decode().split(','):
            if dep:
                include(dep)
        if key in ('mt7921e', 'amdgpu', 'nouveau'):
            alias = {'mt7921e': b'pci:v000014C3d00000616', 'amdgpu': b'pci:v00001002d*sv*sd*bc03sc00',
                     'nouveau': b'pci:v000010DEd*sv*sd*bc03'}[key]
            if b'alias=' + alias not in raw:
                raise ValueError('Missing PCI alias for ' + key)
            print('PCI alias', key, alias.decode())
        disk.add('modules/' + key + '.ko', raw)
        lines.append('insmod /modules/' + key + '.ko || echo "module error ' + key + '"')

    for key in ('aesni_intel ccm cmac ctr ecb sha256_generic ghash_clmulni_intel '
                'i8042 atkbd psmouse evdev hid_generic usbhid xhci_pci i2c_hid_acpi '
                'rfkill virtio_pci virtio_gpu bochs drm_display_helper drm_ttm_helper '
                'gpu_sched amdxcp video i2c_algo_bit snd_hda_codec_hdmi').split():
        if key in objects:
            include(key)
    for key in ('amdgpu', 'nouveau', 'mt7921e', 'mac80211'):
        include(key)
    disk.add('load-drivers', ('\n'.join(lines) + '\n').encode())
    lines.clear()
    include('mac80211_hwsim')
    disk.add('load-simulation', ('\n'.join(lines) + '\n').encode())


def wanted(p):
    if p.startswith('usr/lib/x86_64-linux-gnu/') and p.count('/') == 3 and '.so' in p:
        return 'libvulkan_' not in p or p.endswith(('_lvp.so', '_radeon.so', '_nouveau.so'))
    if p.startswith('usr/lib/firmware/'):
        return ('/amdgpu/' in p or '7922' in p or '/nvidia/gb20' in p or
                '/nvidia/ga102/gsp/gsp-570.144.bin' in p or 'regulatory.db' in p)
    return (p.startswith(('usr/lib64/', 'usr/share/X11/xkb/', 'usr/share/libdrm/')) or
            p.endswith(('/copyright', '/lvp_icd.json', '/radeon_icd.json', '/nouveau_icd.json')) or
            p in ('usr/bin/busybox', 'usr/bin/glslang', 'usr/sbin/hostapd', 'usr/sbin/iw',
                  'usr/sbin/wpa_cli', 'usr/sbin/wpa_supplicant', 'usr/sbin/lspci'))


def base(out, cache):
    disk = Ramdisk()
    objects = {}
    for path in ('dev', 'proc', 'sys', 'tmp', 'run', 'home/nexus', 'etc', 'usr/sbin'):
        disk.add(path, mode=stat.S_IFDIR | 0o755)
    for path in ('bin', 'sbin', 'lib', 'lib64'):
        disk.link(path, 'usr/' + path)
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        for data in pool.map(lambda n: download(n, cache), PACKAGES):
            for p, entry, tar in members(data):
                if p.endswith('.ko.xz'):
                    objects[p.split('/')[-1][:-6].replace('-', '_')] = tar.extractfile(entry).read()
                elif p.endswith('/vmlinuz'):
                    (out / 'vmlinuz').write_bytes(tar.extractfile(entry).read())
                elif p.startswith('usr/include/') and p.endswith('.h'):
                    dest = out / p
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    dest.write_bytes(tar.extractfile(entry).read())
                elif wanted(p):
                    if entry.issym():
                        disk.link(p, entry.linkname)
                    else:
                        disk.add(p, tar.extractfile(entry).read(), stat.S_IFREG | entry.mode)
    for file in ('regulatory.db', 'regulatory.db.p7s'):
        disk.link('usr/lib/firmware/' + file, file + '-upstream')
    for path in ('nvidia/gb205', 'nvidia/gb202/gsp/fmc-570.144.bin', 'nvidia/ga102/gsp/gsp-570.144.bin',
                 'mediatek/WIFI_MT7922_patch_mcu_1_1_hdr.bin', 'mediatek/WIFI_RAM_CODE_MT7922_1.bin'):
        if 'usr/lib/firmware/' + path not in disk.entries:
            raise ValueError('Missing firmware ' + path)
    modules(disk, objects)
    objects.clear()
    libs = disk.entries
    prefix = 'usr/lib/x86_64-linux-gnu/'
    loader = libs[prefix + 'libvulkan.so.1'][1].decode()
    (out / 'libvulkan.so.1').write_bytes(libs[prefix + loader][1])
    disk.write(out / 'base.gz')


def assemble(build, out):
    disk = Ramdisk()
    build.run(build.compiler(), 'cc', '-target', 'x86_64-linux-gnu.2.41', '-O2', '-Wall', '-Werror',
              '-I', out / 'usr/include', HERE / 'hardware_gpu.c', out / 'libvulkan.so.1', '-o', out / 'nexus-gpu')
    for file, dest in [('hardware_init.sh', 'init'), ('hardware_wifi.sh', 'usr/bin/nexus-wifi'),
                       ('aurora_sky.vert', 'sky.vert'), ('aurora_sky.frag', 'sky.frag'),
                       ('hardware.vert', 'triangle.vert'), ('hardware.frag', 'triangle.frag')]:
        disk.add(dest, (HERE / file).read_bytes().replace(b'\r\n', b'\n'))
    for src, dest in [(out / 'nexus-gpu', 'nexus-gpu'), (build.OUT / 'desktop.elf', 'desktop'),
                      (build.OUT / 'aurora_app.elf', 'aurora-app')]:
        disk.add('usr/bin/' + dest, src.read_bytes())
    disk.write(out / 'apps.gz')
    (out / 'initrd.gz').write_bytes((out / 'base.gz').read_bytes() + (out / 'apps.gz').read_bytes())


def test(build, out):
    command = [build.QEMU, *build.desktop_cpu_options(), '-m', '3072', '-smp', '2', '-display', 'none',
               '-nic', 'none', '-no-reboot', '-monitor', 'none', '-serial', 'stdio', '-vga', 'none',
               '-device', 'virtio-vga', '-kernel', out / 'vmlinuz', '-initrd', out / 'initrd.gz',
               '-append', 'console=ttyS0 quiet panic=1 nexus.test']
    log = out / 'test.log'
    with log.open('wb') as stream:
        subprocess.run(command, timeout=150, stdout=stream, stderr=subprocess.STDOUT, check=True)
    text = log.read_text(errors='replace')
    for error in ('module error', 'Unknown symbol', 'Kernel panic', 'AURORA NETWORK APPLY'):
        if error in text:
            raise RuntimeError(f'{error} in {log}')
    for marker in ['CPU excluded from hardware results', 'VULKAN PASS software',
                   'Rejected simulated PCI device and public profile', 'Radio soft block and unblock passed',
                   'WIFI PASS simulated WPA2 DHCP ICMP disconnect',
                   'AURORA VULKAN SKY', 'AURORA INPUT keyboard', 'AURORA INPUT pointer', 'AURORA READY', 'AURORA WINDOW app=nexus.home']:
        if marker not in text:
            raise RuntimeError(f'Missing {marker} in {log}')
        print('Verified', marker)


def main(build, argv):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cache', type=Path, default=build.OUT / 'hardware-deb')
    parser.add_argument('--output', type=Path, default=build.OUT / 'hardware')
    parser.add_argument('--test', action='store_true')
    parser.add_argument('--reuse-desktop', action='store_true')
    options = parser.parse_args(argv)
    out = options.output.resolve()
    out.mkdir(exist_ok=True, parents=True)
    options.cache.mkdir(exist_ok=True, parents=True)
    if not options.reuse_desktop:
        spec = importlib.util.spec_from_file_location('aurora', HERE / 'aurora.py')
        aurora = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(aurora)
        aurora.build()
    base(out, options.cache)
    assemble(build, out)
    print('Aurora Linux boot files', out)
    if options.test:
        test(build, out)
