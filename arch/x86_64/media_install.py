#!/usr/bin/env python3
"""Desktop media stack from Debian onto a NexusOS desktop disk (FAT root): screen sharing (PipeWire + portal) and more.

    python -I arch/x86_64/media_install.py lock [--allow-older] [--add-group G]  # re-resolve media-lock.json (signed indices)
    python -I arch/x86_64/media_install.py sdk                                  # PipeWire/SPA headers -> out/media-sdk
    python -I arch/x86_64/media_install.py install <disk.img> [--groups screencast] [--grow MIB] [--cache DIR] [--report PATH]

Groups (Debian 13 trixie + updates/security; each group its own dependency closure; chrome-lock.json packages count as
present, they are on every desktop disk):
  screencast  PipeWire 1.4 (pipewire, pipewire-bin, SPA plugins), WirePlumber 0.5, xdg-desktop-portal 1.20 (the portal
              frontend Chrome and Firefox call for getDisplayMedia()) and the D-Bus session bus (dbus-daemon, dbus-send).
              Aurora starts the session bus, PipeWire and WirePlumber itself when the disk has no service manager
              (aurora_mediasession.c); the Aurora portal backend (/usr/libexec/xdg-desktop-portal-aurora, nexus_portal.c +
              nexus_screencast.c) offers ScreenCast and Screenshot through Aurora's ext-image-copy-capture-v1. WirePlumber
              is configured for video only (no ALSA/BlueZ/V4L2 monitors: applications keep playing through the kernel mixer,
              arch/x86_64/sound.c; /usr/share/wireplumber/wireplumber.conf.d/90-nexus-video-only.conf).

The pipeline is wine_install.py's (signed InRelease -> Packages.xz -> closure -> every .deb pinned by URL + size + SHA-256 +
snapshot.debian.org fallback in media-lock.json; installing only uses the lock, verifies every .deb, runs no maintainer
script), through apps_install.py's FAT32 engine (analysis first, sparse working copy, reserved prefix checked; existing
files are never overwritten). /nexus/media-installed.json records what was installed.
Licenses: PipeWire MIT/LGPL-2.1-or-later, WirePlumber MIT, xdg-desktop-portal LGPL-2.1-or-later, D-Bus AFL-2.1 OR
GPL-2.0-or-later, Lua MIT - user space only; nothing enters the kernel.
"""
from pathlib import Path, PurePosixPath
import argparse
import functools
import hashlib
import importlib.util
import json
import os
import shutil
import sys
import time

HERE = Path(__file__).resolve().parent
LOCK = HERE / 'media-lock.json'
OUT = HERE / 'out'
SDK = OUT / 'media-sdk'
VERSION = 1
NAME = 'media'
_nexus_paths_spec = importlib.util.spec_from_file_location('nexus_paths', HERE / 'nexus_paths.py')
nexus_paths = importlib.util.module_from_spec(_nexus_paths_spec); _nexus_paths_spec.loader.exec_module(nexus_paths)
DEFAULT_CACHE = nexus_paths.file('NEXUS_MEDIA_PKGS', OUT / 'media-packages')

_spec = importlib.util.spec_from_file_location('media_wine_install', HERE / 'wine_install.py')
wi = importlib.util.module_from_spec(_spec); _spec.loader.exec_module(wi)
ai, InstallError, fold = wi.ai, wi.InstallError, wi.fold

GROUPS = {
    'screencast': {'trixie': ['pipewire', 'pipewire-bin', 'libspa-0.2-modules', 'wireplumber', 'xdg-desktop-portal',
                              'dbus-daemon', 'dbus-bin', 'dbus-session-bus-common']},
    # desk3 round 2: the default applications' helpers (Media Player, Preview, Disk Utility, Date & Time)
    'player': {'trixie': ['libavformat61', 'libavcodec61', 'libavutil59', 'libswscale8', 'libswresample5']},
    'documents': {'trixie': ['poppler-utils']},
    'disktools': {'trixie': ['dosfstools', 'exfatprogs', 'e2fsprogs', 'cryptsetup-bin', 'fdisk', 'fuse2fs']},
    'datetime': {'trixie': ['tzdata']},
    # desk3b: RemoteDesktop.ConnectToEIS - libeis (the server side, in the portal backend) and libei (what clients link)
    'remotedesktop': {'trixie': ['libeis1', 'libei1']},
}
SDK_PACKAGES = ['libpipewire-0.3-dev', 'libspa-0.2-dev', 'libavcodec-dev', 'libavformat-dev', 'libavutil-dev', 'libswscale-dev',
                'libswresample-dev', 'libstb-dev', 'liblzma-dev', 'libzstd-dev', 'zlib1g-dev',   # stb: Preview; lzma/zstd/zlib: Archive Utility
                'libei-dev', 'libeis-dev']   # desk3b: libei.h/libeis.h (the portal's EIS server, the EIS test client; the libraries are dlopen'ed)
SDK_PATHS = ('usr/include/pipewire-0.3/', 'usr/include/spa-0.2/', 'usr/include/x86_64-linux-gnu/libav', 'usr/include/x86_64-linux-gnu/libsw',
             'usr/include/stb/', 'usr/include/lzma', 'usr/include/zstd', 'usr/include/zlib.h', 'usr/include/zconf.h', 'usr/include/libei-1.0/')
SKIP = {
    'debconf': 'maintainer-script configuration only',
    'debconf-2.0': 'virtual package of debconf (maintainer-script configuration only)',
    'adduser': 'maintainer scripts create system users; the session bus and PipeWire run as the desktop user',
    'systemd-sysusers': 'maintainer scripts create system users (alternative of adduser)',
    'init-system-helpers': 'service management helpers (no systemd on NexusOS)',
    'default-dbus-session-bus': 'virtual package: the session bus comes from dbus-daemon (a root of this lock)',
    'dbus-session-bus': 'virtual package: the session bus comes from dbus-daemon (a root of this lock)',
    'default-dbus-system-bus': 'virtual package: no system bus is needed for the session media stack',
    'dbus-system-bus': 'virtual package: no system bus is needed for the session media stack',
    'libcap2-bin': 'setcap/getcap for maintainer scripts',
    'perl-base': 'maintainer scripts',
    'systemd': 'no systemd on NexusOS (Aurora/nexusd start the session services)',
    'libsystemd0': 'present on the desktop disk (chrome-lock.json) or not needed',
    'rtkit': 'realtime scheduling broker (PipeWire falls back to its own nice level)',
    'pipewire-audio': 'PipeWire as the audio server is not installed: the kernel mixer serves ALSA clients (sound.c)',
    'pipewire-pulse': 'PipeWire as the audio server is not installed: the kernel mixer serves ALSA clients (sound.c)',
    'pipewire-alsa': 'PipeWire as the audio server is not installed: the kernel mixer serves ALSA clients (sound.c)',
    'libspa-0.2-bluetooth': 'Bluetooth audio needs SCO/ISO (not available)',
    'xdg-desktop-portal-gtk': 'the Aurora backend (xdg-desktop-portal-aurora) implements the portals',
    'xdg-desktop-portal-backend': 'virtual package: the Aurora backend (xdg-desktop-portal-aurora) implements the portals',
    'fuse3': 'the document portal (xdg-document-portal) needs FUSE mounts; screen sharing does not',
    'bubblewrap': 'icon validation sandbox of the portal (not used by ScreenCast/Screenshot)',
    'geoclue-2.0': 'location portal service (not offered)',
    # Loaded only on demand by PipeWire modules / SPA plugins / portal helpers that the video-only session never uses.
    'gstreamer1.0-plugins-good': 'notification-sound validation plugins of the portal (screen sharing does not use them)',
    'gstreamer1.0-plugins-base': 'notification-sound validation plugins of the portal (screen sharing does not use them)',
    'libffado2': 'FireWire audio module of PipeWire (not loaded: audio stays on ALSA)',
    'libroc0.4': 'ROC network-audio module of PipeWire (not loaded)',
    'libmysofa1': 'spatial-audio filter of PipeWire (not loaded)',
    'liblilv-0-0': 'LV2 filter plugins of PipeWire (not loaded)',
    'libwebrtc-audio-processing-1-3': 'echo-cancel plugin of PipeWire (not loaded)',
    'libfftw3-single3': 'filter-graph plugin of PipeWire (not loaded)',
    'libpulse0': 'PulseAudio tunnel module of PipeWire (not loaded)',
    'libv4l-0t64': 'V4L2 camera plugin of PipeWire (cameras stay on V4L2 directly; WirePlumber does not monitor them)',
    'x11-common': 'X11 init-script helpers (not needed by PipeWire)',
    'lsb-base': 'init-script helpers (no SysV init scripts run on NexusOS)',
    'sysvinit-utils': 'init-script helpers (no SysV init scripts run on NexusOS)',
}
ENTRY_POINTS = {'screencast': ['/usr/bin/pipewire', '/usr/bin/wireplumber', '/usr/libexec/xdg-desktop-portal', '/usr/bin/dbus-daemon',
                               '/usr/bin/dbus-send', '/usr/share/dbus-1/session.conf'],
                'player': ['/usr/lib/x86_64-linux-gnu/libavformat.so.61', '/usr/lib/x86_64-linux-gnu/libavcodec.so.61',
                           '/usr/lib/x86_64-linux-gnu/libswscale.so.8', '/usr/lib/x86_64-linux-gnu/libswresample.so.5'],
                'documents': ['/usr/bin/pdftoppm', '/usr/bin/pdfinfo'],
                'disktools': ['/usr/sbin/mkfs.fat', '/usr/sbin/mkfs.exfat', '/usr/sbin/mkfs.ext4', '/usr/sbin/e2fsck', '/usr/sbin/fsck.fat',
                              '/usr/sbin/fsck.exfat', '/usr/sbin/cryptsetup', '/usr/sbin/sfdisk'],
                'datetime': ['/usr/share/zoneinfo/UTC', '/usr/share/zoneinfo/Asia/Kolkata'],
                'remotedesktop': ['/usr/lib/x86_64-linux-gnu/libeis.so.1', '/usr/lib/x86_64-linux-gnu/libei.so.1']}
# WirePlumber 0.5: video only. Without this its ALSA monitor would open every sound card as a PipeWire sink/source.
WIREPLUMBER_CONF = b'''# NexusOS (arch/x86_64/media_install.py): PipeWire carries screen-sharing video only; applications play and record
# through ALSA directly (the kernel mixes them, arch/x86_64/sound.c), so WirePlumber must not take the sound cards.
wireplumber.profiles = {
  main = {
    monitor.alsa = disabled
    monitor.alsa-midi = disabled
    monitor.bluez = disabled
    monitor.bluez-midi = disabled
    monitor.v4l2 = disabled
    monitor.libcamera = disabled
    support.logind = disabled
  }
}
'''


def log(*args): print('[%s]' % NAME, *args, flush=True)


def present_packages():
    return {p['name']: p['version'] for p in json.loads((HERE / 'chrome-lock.json').read_text())}


def make_lock(allow_older=False):
    """Signed indices -> dependency closure -> media-lock.json (wine_install.py's verified pipeline, trixie only)."""
    previous = json.loads(LOCK.read_bytes()) if LOCK.exists() else {}
    keyring = previous.get('keyring') or json.loads((HERE / 'wine-lock.json').read_bytes())['keyring']
    wi.MIRRORS = {s: wi.MIRRORS[s] for s in wi.TRIXIE}
    packages, meta, keyring = wi.verified_indices(keyring, previous.get('suites'), allow_older, False)
    packages['sid'] = {}
    wi.GROUPS, wi.SKIP = GROUPS, SKIP
    selected, skipped, satisfied = wi.resolve(packages, present_packages())
    sdk = []
    for name in SDK_PACKAGES:
        candidates = [s for suite in wi.TRIXIE for s in packages[suite].get(name, [])]
        if not candidates: raise InstallError('no %s in trixie' % name)
        top = max(candidates, key=functools.cmp_to_key(lambda a, b: wi.version_compare(a['Version'], b['Version'])))
        if not wi.POOL_PATH.fullmatch(top['Filename']): raise InstallError('bad Filename for ' + name)
        sdk.append({'name': name, 'version': top['Version'], 'url': wi.MIRRORS['trixie'] + top['Filename'], 'sha256': top['SHA256'],
                    'bytes': int(top['Size']), 'kind': 'deb', 'suite': 'trixie', 'filename': 'debs/' + PurePosixPath(top['Filename']).name})
    for p in list(selected.values()) + sdk:
        p['snapshot'] = wi.snapshot_lookup(p['name'], p['version'], PurePosixPath(p['filename']).name, p['bytes']) or \
            wi.snapshot_url(p['suite'], meta[p['suite']]['date'], p['url'][len(wi.MIRRORS[p['suite']]):])
    lock = {'format': VERSION, 'generated': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()), 'suites': meta, 'keyring': keyring,
            'present_from_chrome_lock': dict(sorted(satisfied.items())), 'skipped': dict(sorted(skipped.items())),
            'packages': sorted(selected.values(), key=lambda p: p['name']), 'sdk': sdk}
    LOCK.write_bytes((json.dumps(lock, indent=1) + '\n').encode())
    log('wrote', LOCK, len(selected), 'packages,', len(sdk), 'sdk packages,', len(skipped), 'skipped')
    for p in lock['packages'] + sdk: log('  %-34s %-28s %8.1f KiB %s' % (p['name'], p['version'], p['bytes'] / 1024, ','.join(p.get('needed_by', ['sdk']))))


def add_group(name, allow_older=False):
    """desk3b: resolve one new group (and new SDK packages) against freshly verified indices and add them to media-lock.json
    without touching the packages already pinned (a full `lock` would move every pin to the newest version)."""
    previous = json.loads(LOCK.read_bytes())
    if name not in GROUPS: raise SystemExit('unknown group ' + name)
    pinned = any(name in p.get('needed_by', []) for p in previous['packages'])   # then only new SDK packages are added
    wi.MIRRORS = {s: wi.MIRRORS[s] for s in wi.TRIXIE}
    packages, meta, keyring = wi.verified_indices(previous['keyring'], previous.get('suites'), allow_older, False)
    packages['sid'] = {}
    present = present_packages(); present.update({p['name']: p['version'] for p in previous['packages']})
    wi.GROUPS, wi.SKIP = {name: GROUPS[name]}, SKIP
    selected, skipped, satisfied = wi.resolve(packages, present) if not pinned else ({}, {}, {})
    added = []
    for p in selected.values():
        p['snapshot'] = wi.snapshot_lookup(p['name'], p['version'], PurePosixPath(p['filename']).name, p['bytes']) or \
            wi.snapshot_url(p['suite'], meta[p['suite']]['date'], p['url'][len(wi.MIRRORS[p['suite']]):])
        previous['packages'].append(p); added.append(p)
    pinned_sdk = {e['name'] for e in previous['sdk']}
    for sdk_name in SDK_PACKAGES:
        if sdk_name in pinned_sdk: continue
        candidates = [x for suite in wi.TRIXIE for x in packages[suite].get(sdk_name, [])]
        if not candidates: raise InstallError('no %s in trixie' % sdk_name)
        top = max(candidates, key=functools.cmp_to_key(lambda a, b: wi.version_compare(a['Version'], b['Version'])))
        if not wi.POOL_PATH.fullmatch(top['Filename']): raise InstallError('bad Filename for ' + sdk_name)
        entry = {'name': sdk_name, 'version': top['Version'], 'url': wi.MIRRORS['trixie'] + top['Filename'], 'sha256': top['SHA256'],
                 'bytes': int(top['Size']), 'kind': 'deb', 'suite': 'trixie', 'filename': 'debs/' + PurePosixPath(top['Filename']).name}
        entry['snapshot'] = wi.snapshot_lookup(sdk_name, entry['version'], PurePosixPath(entry['filename']).name, entry['bytes']) or \
            wi.snapshot_url('trixie', meta['trixie']['date'], top['Filename'])
        previous['sdk'].append(entry); added.append(entry)
    previous['packages'].sort(key=lambda x: x['name'])
    previous['skipped'] = dict(sorted({**previous.get('skipped', {}), **skipped}.items()))
    previous['present_from_chrome_lock'] = dict(sorted({**previous.get('present_from_chrome_lock', {}), **{k: v for k, v in satisfied.items() if k not in {p['name'] for p in previous['packages']}}}.items()))
    previous['suites'] = meta; previous['generated'] = time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())
    LOCK.write_bytes((json.dumps(previous, indent=1) + '\n').encode())
    log('added group', name, ':', ', '.join('%s %s' % (x['name'], x['version']) for x in added))


def prepare_sdk(cache=DEFAULT_CACHE):
    """Headers of SDK_PACKAGES (pinned in media-lock.json) under out/media-sdk/usr/include; rebuilt when the lock changes."""
    lock = json.loads(LOCK.read_bytes()); stamp = SDK / 'lock.sha256'
    want = hashlib.sha256(json.dumps(lock['sdk'], sort_keys=True).encode()).hexdigest()
    if stamp.exists() and stamp.read_text().strip() == want: return SDK / 'usr/include'
    if SDK.exists(): shutil.rmtree(SDK)
    Path(cache).mkdir(parents=True, exist_ok=True)
    for entry in lock['sdk']:
        deb = wi.fetch_package(entry, Path(cache))
        with ai.open_payload(entry, deb) as archive:
            for member in archive:
                name = ai.safe_member(member.name)
                if not member.isfile() or not name.startswith(SDK_PATHS): continue
                target = SDK.joinpath(*PurePosixPath(name).parts)
                target.parent.mkdir(parents=True, exist_ok=True); target.write_bytes(archive.extractfile(member).read())
    stamp.write_text(want + '\n')
    log('SDK headers in', SDK / 'usr/include')
    return SDK / 'usr/include'


class MediaInstaller(ai.Installer):
    def existing(self, path, kind, art, bucket, mtime):
        if path == 'usr/include' or path.startswith('usr/include/'):
            self.skip('development headers', '/' + path, bucket); return None
        if path.startswith(('usr/lib/systemd/', 'lib/systemd/', 'usr/lib/sysusers.d/', 'usr/lib/tmpfiles.d/')):
            self.skip('systemd unit/sysusers/tmpfiles data (no systemd on NexusOS)', '/' + path, bucket); return None
        if path.startswith('usr/share/doc/') and not path.endswith('/copyright') and kind != 'dir':
            self.skip('documentation', '/' + path, bucket); return None
        if path.startswith('usr/share/man/') or path.startswith('usr/share/locale/'):
            self.skip('manual pages and translations', '/' + path, bucket); return None
        return super().existing(path, kind, art, bucket, mtime)

    def put_bytes(self, path, data, bucket, now):
        r = self.existing(path, 'file', {'name': NAME + '_install', 'app': bucket}, bucket, now)
        if r is None: return
        d, leaf, ent = r
        if ent is not None:
            if not ent.is_dir and not ent.is_link and ent.size == len(data) and ent.first >= 2 and b''.join(self.vol.read_file(ent.first, ent.size)) == data:
                self.stat(bucket)['files_identical'] += 1; return
            self.conflict(path, 'existing file differs (kept)', {'name': NAME + '_install'}, bucket); return
        self.vol.write_file(d, leaf, len(data), [data], now); self.changes += 1; self.created.append('/' + path)

    def finish(self, versions):
        now = time.time()
        if 'screencast' in self.groups_installed:
            self.put_bytes('usr/share/wireplumber/wireplumber.conf.d/90-nexus-video-only.conf', WIREPLUMBER_CONF, 'screencast', now)
        for (top, n), app in sorted(self.usr_names.items()):           # merged-usr emulation
            target = '/usr/%s/%s' % (top, n)
            d = self.walk(top, False)
            ent = d.names.get(fold(n)) if d else None
            if ent is not None and not (ent.is_link and ent.name == n and self.read_link(ent) == target):
                self.skip('merged-usr link: existing entry kept', '/%s/%s' % (top, n)); continue
            self.managed_link('%s/%s' % (top, n), target, app, now)
        for pkg in self.by_name:
            if pkg not in self.licenses: self.licenses[pkg] = 'none'
        d = self.walk('nexus', True, now, NAME); mname = NAME + '-installed.json'
        ent = d.names.get(fold(mname))
        old = {}
        if ent is not None and not ent.is_dir and ent.first >= 2 and ent.size:
            try: old = json.loads(b''.join(self.vol.read_file(ent.first, ent.size)))
            except ValueError: old = {}
        packages = {p['name']: p for p in old.get('packages', []) if isinstance(p, dict) and 'name' in p}
        for a in self.artifacts: packages[a['name']] = {'name': a['name'], 'version': a['version'], 'group': a['app']}
        manifest = {'format': VERSION, 'installer': 'arch/x86_64/media_install.py', 'lock_sha256': self.lock_sha256,
                    'groups': sorted(set(old.get('groups', [])) | set(self.groups_installed)), 'packages': [packages[k] for k in sorted(packages)],
                    'symlinks_created': sorted(set(old.get('symlinks_created', [])) | set(self.managed_links)),
                    'maintainer_scripts_not_run': sorted(self.by_name)}
        self.manifest = manifest
        data = (json.dumps(manifest, indent=1) + '\n').encode()
        if ent is None: self.vol.write_file(d, mname, len(data), [data], now); self.changes += 1; return
        if ent.first >= 2 and b''.join(self.vol.read_file(ent.first, ent.size)) == data: return
        if self.vol.writable and ent.first >= 2:
            old_chain = self.vol.chain(ent.first)
            for c in old_chain: self.vol.fat_set(c, 0)
            self.vol.free += len(old_chain)
        clusters = self.vol.alloc((len(data) + self.vol.cl - 1) // self.vol.cl)
        if self.vol.writable:
            off = 0
            for c, k in self.vol.runs(clusters):
                self.vol.wr(self.vol.cl_off(c), data[off:off + k * self.vol.cl].ljust(k * self.vol.cl, b'\0')); off += k * self.vol.cl
        self.vol.set_entry_data(d, ent, clusters[0] if clusters else 0, len(data), now); self.changes += 1


def install(argv):
    ap = argparse.ArgumentParser(prog='media_install.py install')
    ap.add_argument('disk'); ap.add_argument('--grow', type=int, metavar='MIB')
    ap.add_argument('--groups', default='screencast'); ap.add_argument('--cache', default=str(DEFAULT_CACHE)); ap.add_argument('--report', default=None)
    ap.add_argument('--in-place', action='store_true', help='write the given scratch image itself (no working copy; for disposable test copies)')
    args = ap.parse_args(argv)
    t0 = time.time(); disk = Path(args.disk).resolve()
    if 'new folder' in str(disk).lower(): raise SystemExit('refusing the real desktop tree')
    if not disk.is_file(): raise SystemExit('no such disk image: %s' % disk)
    groups = {g.strip() for g in args.groups.split(',') if g.strip()}
    if not groups or groups - set(GROUPS): raise SystemExit('--groups: choose from ' + ','.join(GROUPS))
    cache = Path(args.cache).resolve(); cache.mkdir(parents=True, exist_ok=True)
    report_path = Path(args.report).resolve() if args.report else cache / (NAME + '-install-report.json')
    lock_bytes = LOCK.read_bytes(); lock = json.loads(lock_bytes)
    artifacts = [dict(p) for p in lock['packages'] if groups & set(p['needed_by'])]
    for a in artifacts: a['app'] = sorted(set(a['needed_by']) & groups)[0]
    paths = {a['name']: wi.fetch_package(a, cache) for a in artifacts}
    log('%d packages verified (%.1f MiB) in %.1fs' % (len(artifacts), sum(a['bytes'] for a in artifacts) / 2**20, time.time() - t0))
    entry_points = [p for g in sorted(groups) for p in ENTRY_POINTS[g]]
    report = {'disk': str(disk), 'lock_sha256': wi.sha256(lock_bytes), 'groups': sorted(groups)}
    st0 = disk.stat(); head0 = ai.prefix_digest(disk, 0, ai.BASE)
    vol = ai.Volume(disk, writable=False)
    try:
        ana = MediaInstaller(vol, artifacts, paths, groups); ana.lock_sha256 = report['lock_sha256']; ana.groups_installed = groups
        for art in artifacts: ana.install_artifact(art)
        ana.finish({})
        needed, free_clusters, cl, spc, ncl = vol.allocated, vol.free_start, vol.cl, vol.spc, vol.nclusters
    finally:
        vol.close()
    if ana.fatal:
        report.update(result='aborted', fatal=ana.fatal, **ai.details(ana)); ai.write_report(report_path, report)
        raise SystemExit('installation aborted before writing: %r' % ana.fatal[:10])
    grow_clusters, do_grow = 0, False
    if args.grow:
        do_grow = args.grow * 1024 * 1024 > st0.st_size
        if do_grow: grow_clusters = ai.format_geometry((args.grow * 1024 * 1024 - ai.BASE) // ai.SECTOR, spc)[3] - ncl
    if needed > free_clusters + grow_clusters:
        raise SystemExit('not enough space: need %.1f MiB, have %.1f MiB (use --grow MIB)' % (needed * cl / 2**20, (free_clusters + grow_clusters) * cl / 2**20))
    if ana.changes == 0 and not do_grow: log('nothing to do; image untouched'); return 0
    if args.in_place and do_grow: raise SystemExit('--in-place cannot grow the image')
    temp = disk if args.in_place else disk.with_name('.%s-install-%d.img' % (NAME, os.getpid()))
    try:
        if args.in_place: pass
        elif do_grow: ai.grow(disk, temp, args.grow)
        else: ai.sparse_copy(disk, temp)
        vol = ai.Volume(temp, writable=True)
        try:
            inst = MediaInstaller(vol, artifacts, paths, groups); inst.lock_sha256 = report['lock_sha256']; inst.groups_installed = groups
            for art in artifacts: inst.install_artifact(art)
            inst.finish({})
            if inst.fatal: raise InstallError('fatal problems while writing: %r' % inst.fatal[:5])
            vol.flush()
            links = ai.check_links(inst, entry_points)
            broken = [p for p, state in links.items() if state == 'missing or dangling']
            if broken: raise InstallError('entry points do not resolve after the install: ' + ', '.join(broken))
        finally:
            vol.close()
        skip = (446 + 12, 446 + 16) if do_grow else None
        if args.in_place:
            if ai.prefix_digest(disk, 0, ai.BASE) != head0: raise InstallError('reserved prefix changed')
        else:
            if ai.prefix_digest(temp, 0, ai.BASE, skip) != ai.prefix_digest(disk, 0, ai.BASE, skip): raise InstallError('reserved prefix changed')
            st1 = disk.stat()
            if (st1.st_size, st1.st_mtime_ns) != (st0.st_size, st0.st_mtime_ns) or ai.prefix_digest(disk, 0, ai.BASE) != head0:
                raise InstallError('disk changed during installation; stop QEMU and retry')
            os.replace(temp, disk)
    finally:
        if not args.in_place and temp.exists(): temp.unlink()
    report.update(result='installed', changes=inst.changes, seconds=round(time.time() - t0, 1), link_checks=links, **ai.details(inst))
    ai.write_report(report_path, report)
    log('installed %d packages, %d changes, %d conflicts in %.1fs; report %s' % (len(artifacts), inst.changes, len(inst.conflicts), time.time() - t0, report_path))
    return 0


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if argv[:1] == ['lock']:
        lp = argparse.ArgumentParser(prog='media_install.py lock'); lp.add_argument('--allow-older', action='store_true')
        lp.add_argument('--add-group', metavar='GROUP', help='pin only this new group (and new SDK packages), keep every other pin')
        a = lp.parse_args(argv[1:])
        if a.add_group: add_group(a.add_group, a.allow_older); return 0
        make_lock(a.allow_older); return 0
    if argv[:1] == ['sdk']:
        sp = argparse.ArgumentParser(prog='media_install.py sdk'); sp.add_argument('--cache', default=str(DEFAULT_CACHE))
        prepare_sdk(Path(sp.parse_args(argv[1:]).cache)); return 0
    if argv[:1] == ['install']: return install(argv[1:])
    raise SystemExit(__doc__)


if __name__ == '__main__':
    try: sys.exit(main())
    except InstallError as e: raise SystemExit('media_install: ' + str(e))
