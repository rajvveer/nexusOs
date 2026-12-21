#!/usr/bin/env python3
"""The NexusOS Android disk: Android apps in the Aurora desktop, the way ChromeOS runs them.

One sparse image file on the host, attached by `build.py desktop` / `chrome` as one more disk whenever the file exists,
mounted by the system at /android (kernel ext4 driver; fstab line of android_install.py) and holding:

  /rootfs                     Waydroid's LineageOS 20 (system image as root, vendor image at /rootfs/vendor) with the
                              edits of tests/android_image.py patch() for multi-window mode: every Android app is an
                              Aurora window of its own. Android's own data (/rootfs/data: installed apps, settings)
                              lives here too, so the system disk does not grow with it.
  /nexus/bin/android-session  arch/x86_64/android_user.c built static (out/android_session.elf), set-user-ID root and
                              executable by the desktop user's group only (04750 root:1000): Aurora starts it as
                              `android-session daemon` at login (desktop.c android_session_boot); it lists the apps in
                              Launchpad/Spotlight and starts Android (an LXC-like container: arch/x86_64/android_user.c)
                              when an app is opened. Then `android-session launch|install|uninstall|stop|status`.
  /nexus/android-disk.json    what was put on the disk (the image files, the Android build).
  /nexus/preinstall/*.apk     apps android-session installs once, after Android's first boot (as user apps: they update
                              themselves and can be uninstalled); `--store` puts the F-Droid app store there.

    python -I arch/x86_64/build.py android-disk create --system SYSTEM --vendor VENDOR [--size 16G]
                          SYSTEM / VENDOR: Waydroid's system and vendor images, the .img files or the .zip downloads
                          (sourceforge.net/projects/waydroid, x86_64; pinned in android-lock.json when present)
    python -I arch/x86_64/build.py android-disk update [--session FILE]
                          put the current android-session build (and the patch() edits) on an existing disk
    python -I arch/x86_64/build.py android-disk store [--apk F-Droid.apk]
                          the F-Droid app store (downloaded from f-droid.org unless --apk names the file; its signing
                          certificate is checked either way); `create ... --store` does the same for a new disk
    python -I arch/x86_64/build.py android-disk info | check | path
(the same commands work as `python -I arch/x86_64/android_disk.py ...`; `--disk FILE` names another image.)
Where the file is: the setting NEXUS_ANDROID_DISK (environment or nexus_paths.py set), default
arch/x86_64/out/android64.img next to the system disk. The image is edited only while NexusOS is not running.

Layout: a GPT with one partition (type Linux /home, as the games disk: the kernel never takes it as the root),
partition name and ext4 label "nexus-android". A NexusOS without the disk simply has no Android.
"""
from pathlib import Path
import argparse
import hashlib
import importlib.util
import json
import os
import shutil
import struct
import sys
import tempfile
import time
import uuid
import zipfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
LABEL = 'nexus-android'
SESSION_GUEST = 'nexus/bin/android-session'
RECORD_GUEST = 'nexus/android-disk.json'
SESSION_MODE, SESSION_UID, SESSION_GID = 0o4750, 0, 1000
MIN_SIZE, DEFAULT_SIZE = 6 << 30, 16 << 30
INODE_RATIO = 16384                    # Android's system has many small files; apps add more under /rootfs/data
PREINSTALL_GUEST = 'nexus/preinstall'
FDROID_URL = 'https://f-droid.org/F-Droid.apk'
FDROID_CERT = '43238d512c1e5eb2d6569f4a3afbf5523418b82e0a3ed1552770abb9a9c9ccab'   # SHA-256 of F-Droid's signing certificate


def _module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module); return module


gd = _module('nexus_android_games_disk', HERE / 'games_disk.py')   # the sparse image, GPT and journal helpers
gd.LABEL = LABEL   # this private copy's GPT partition name (write_gpt)


def image_tools():
    return _module('nexus_android_image', ROOT / 'tests' / 'android_image.py')


def default_path():
    paths = _module('nexus_android_paths', HERE / 'nexus_paths.py')
    return paths.android_disk() if hasattr(paths, 'android_disk') else Path(paths.setting('NEXUS_ANDROID_DISK') or HERE / 'out' / 'android64.img')


def volume(path):
    """(byte offset, byte length) of the Android volume; ValueError when the file is not an Android disk."""
    try: base, length = gd.volume(path)
    except ValueError as error: raise ValueError(str(error).replace('games disk', 'Android disk').replace('games-disk', 'android-disk'))
    with open(path, 'rb') as f:
        f.seek(base + 1024); sb = f.read(1024)
    if sb[56:58] != b'\x53\xef': raise ValueError('no ext4 volume in the partition')
    label = sb[120:136].rstrip(b'\0').decode('ascii', 'replace')
    if label != LABEL: raise ValueError('the volume is "%s", not "%s"' % (label, LABEL))
    return base, length


def open_volume(path, write):
    """An ext4lib volume object of the disk (Writer when `write`), the journal replayed first when it needs that."""
    path = Path(path)
    if not path.is_file(): raise SystemExit('no Android disk at %s\nmake one with:  python -I arch/x86_64/build.py android-disk create --system ... --vendor ...' % path)
    if gd.in_use(path): raise SystemExit('the Android disk is in use (NexusOS is running?): shut NexusOS down first, then run this again')
    try: base, length = volume(path)
    except (ValueError, OSError, struct.error) as error: raise SystemExit('%s: %s' % (path, error))
    lib = gd.ext4lib()
    if write:
        if gd.read_only(path): raise SystemExit('%s is read-only on this PC: clear the attribute first' % path)
        if gd.needs_recovery(lib, path, base, length):
            print('[android] NexusOS was not shut down cleanly: replaying the journal first', flush=True)
            gd.replay_journal(lib, path, base, length)
        return lib, lib.Writer(str(path), base=base, length=length)
    overlay = None
    if gd.needs_recovery(lib, path, base, length):
        probe = lib.Ext4(str(path), base=base, length=length)
        lib.journal_replay(probe, apply_to_overlay=True); overlay = probe.overlay; probe.f.close()
    return lib, lib.Ext4(str(path), overlay=overlay, base=base, length=length)


def session_build():
    return HERE / 'out' / 'android_session.elf'


def session_bytes(path=None):
    path = Path(path) if path else session_build()
    if not path.is_file(): raise SystemExit('no %s: build it first (python -I arch/x86_64/build.py)' % path)
    data = path.read_bytes()
    if data[:4] != b'\x7fELF' or data[4] != 2: raise SystemExit('%s is not a 64-bit ELF program' % path)
    phoff, = struct.unpack_from('<Q', data, 0x20); count, = struct.unpack_from('<H', data, 0x38)
    for i in range(count):
        kind, = struct.unpack_from('<I', data, phoff + i * 56)
        if kind == 3: raise SystemExit('%s needs a program loader: the set-user-ID copy must be static (android_session.elf)' % path)
    return data


class Source:
    """A Waydroid image given as the .img file, or as the .zip download (extracted next to the disk, removed after)."""
    def __init__(self, path, member, scratch):
        self.path = Path(path); self.temp = None
        if not self.path.is_file(): raise SystemExit('no such file: %s' % self.path)
        if zipfile.is_zipfile(self.path):
            with zipfile.ZipFile(self.path) as z:
                names = [n for n in z.namelist() if n.rsplit('/', 1)[-1] == member]
                if not names: raise SystemExit('%s has no %s' % (self.path, member))
                self.temp = Path(scratch) / member
                print('[android] extracting %s from %s' % (member, self.path.name), flush=True)
                with z.open(names[0]) as src, open(self.temp, 'wb') as dst: shutil.copyfileobj(src, dst, 8 << 20)
            self.image = self.temp
        else:
            self.image = self.path

    def close(self):
        if self.temp and self.temp.exists(): self.temp.unlink()


def build_fingerprint(fs):
    ino = fs.lookup('rootfs/system/build.prop')
    if ino is None: return ''
    for line in bytes(fs.read_file(fs.read_inode(ino))).decode('utf-8', 'replace').splitlines():
        if line.startswith('ro.system.build.fingerprint=') or line.startswith('ro.build.fingerprint='): return line.split('=', 1)[1].strip()
    return ''


def android_icon(size=256):
    """The "Android" entry's icon (Launchpad, Spotlight, the dock of the whole Android UI): a PNG drawn here, a white
    robot head on a green rounded square, 4x4 supersampled."""
    import zlib
    green_top, green_bottom = (61, 220, 132), (24, 160, 96)
    def inside(x, y):   # coordinates 0..1; 0 outside, 1 background, 2 head
        r = 0.22; cx = min(max(x, r), 1 - r); cy = min(max(y, r), 1 - r)
        if (x - cx) ** 2 + (y - cy) ** 2 > r * r: return 0
        hx, hy, hr = 0.5, 0.66, 0.30                               # the head: upper half of a circle
        if y <= hy and (x - hx) ** 2 + (y - hy) ** 2 <= hr * hr:
            for ex in (0.39, 0.61):                                  # the eyes
                if (x - ex) ** 2 + (y - 0.53) ** 2 <= 0.028 ** 2: return 1
            return 2
        for sx, ex in ((0.36, 0.30), (0.64, 0.70)):                  # the antennae
            t = (y - 0.40) / (0.24 - 0.40)
            if 0 <= t <= 1:
                px = sx + (ex - sx) * t
                if abs(x - px) <= 0.016: return 2
        return 1
    rows = []; n = 4
    for j in range(size):
        row = bytearray([0])
        for i in range(size):
            acc = [0, 0, 0, 0]
            for sj in range(n):
                for si in range(n):
                    x = (i + (si + 0.5) / n) / size; y = (j + (sj + 0.5) / n) / size
                    k = inside(x, y)
                    if not k: continue
                    if k == 2: c = (255, 255, 255)
                    else: c = tuple(int(a + (b - a) * y) for a, b in zip(green_top, green_bottom))
                    acc[0] += c[0]; acc[1] += c[1]; acc[2] += c[2]; acc[3] += 255
            cover = acc[3] // 255
            if cover: row += bytes((acc[0] // cover, acc[1] // cover, acc[2] // cover, acc[3] // (n * n)))
            else: row += b'\0\0\0\0'
        rows.append(bytes(row))
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xFFFFFFFF)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', size, size, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(b''.join(rows), 9)) + chunk(b'IEND', b''))


def apk_certificates(data):
    """SHA-256 digests of the signing certificates in an APK's v2/v3 signature block (no Java needed)."""
    eocd = data.rfind(b'PK\x05\x06', max(0, len(data) - 65557))
    if eocd < 0: raise ValueError('not a zip file')
    cd_offset = struct.unpack_from('<I', data, eocd + 16)[0]
    if cd_offset < 32 or data[cd_offset - 16:cd_offset] != b'APK Sig Block 42': raise ValueError('no v2/v3 APK signature')
    size = struct.unpack_from('<Q', data, cd_offset - 24)[0]
    start = cd_offset - size - 8
    if start < 0 or struct.unpack_from('<Q', data, start)[0] != size: raise ValueError('damaged APK signing block')

    def sequence(blob):
        out, at = [], 0
        while at + 4 <= len(blob):
            n = struct.unpack_from('<I', blob, at)[0]; out.append(blob[at + 4:at + 4 + n]); at += 4 + n
        return out
    found, at = set(), start + 8
    while at + 12 <= cd_offset - 24:
        length, kind = struct.unpack_from('<QI', data, at)
        value = data[at + 12:at + 8 + length]; at += 8 + length
        if kind not in (0x7109871a, 0xf05368c0): continue   # APK Signature Scheme v2, v3
        for signer in sequence(sequence(value)[0]):
            certificates = sequence(sequence(signer)[0])[1]
            found.update(hashlib.sha256(c).hexdigest() for c in sequence(certificates))
    return found


def fdroid_bytes(apk=None):
    """The F-Droid client: the file, else a download from f-droid.org; refused unless F-Droid's key signed it."""
    if apk: data = Path(apk).read_bytes()
    else:
        import urllib.request
        print('[android] downloading %s' % FDROID_URL, flush=True)
        request = urllib.request.Request(FDROID_URL, headers={'User-Agent': 'Mozilla/5.0 (compatible; android-disk)'})
        with urllib.request.urlopen(request, timeout=300) as response: data = response.read()
    try: certificates = apk_certificates(data)
    except (ValueError, struct.error) as error: raise SystemExit('F-Droid APK refused: %s' % error)
    if FDROID_CERT not in certificates: raise SystemExit('F-Droid APK refused: not signed by F-Droid (%s)' % ', '.join(sorted(certificates)))
    return data


def put_store(fs, data):
    fs.ensure_dir(['nexus'], 0o755, 0, 0); fs.ensure_dir(['nexus', 'preinstall'], 0o755, 0, 0)
    fs.put_bytes(data, PREINSTALL_GUEST + '/F-Droid.apk', 0o644, 0, 0)


def put_session(fs, data):
    fs.ensure_dir(['nexus'], 0o755, 0, 0); fs.ensure_dir(['nexus', 'bin'], 0o755, 0, 0)
    fs.put_bytes(data, SESSION_GUEST, SESSION_MODE, SESSION_UID, SESSION_GID)
    fs.put_bytes(android_icon(), 'nexus/android.png', 0o644, 0, 0)


def create(path, size, system, vendor, session=None, store=None):
    path = Path(path)
    if path.exists(): raise SystemExit('%s exists already; an Android disk is never overwritten (delete the file yourself to start over)' % path)
    data = session_bytes(session)
    store_data = fdroid_bytes(None if store == 'download' else store) if store else None
    path.parent.mkdir(parents=True, exist_ok=True)
    lib = gd.ext4lib(); tools = image_tools()
    total = size // gd.SECTOR
    first, last = gd.FIRST_LBA, total - gd.FIRST_LBA - 1
    base, length = first * gd.SECTOR, (last - first + 1) * gd.SECTOR
    made = False; t0 = time.time()
    scratch = Path(tempfile.mkdtemp(prefix='android-disk-', dir=str(path.parent)))
    sources = []
    try:
        sources = [Source(system, 'system.img', scratch), Source(vendor, 'vendor.img', scratch)]
        sysfs = lib.Ext4(str(sources[0].image), base=0); venfs = lib.Ext4(str(sources[1].image), base=0)
        if sysfs.lookup('init') is None or sysfs.lookup('system/build.prop') is None: raise SystemExit('%s is not an Android system image (system as root)' % system)
        if venfs.lookup('build.prop') is None: raise SystemExit('%s is not an Android vendor image' % vendor)
        gd.create_sparse(path, base + length); made = True
        journal = min(lib.default_journal_blocks(length // gd.BLOCK), 16384)
        lib.mkfs(str(path), None, base=base, label=LABEL.encode(), inode_ratio=INODE_RATIO, journal_blocks=journal)
        fs = lib.Writer(str(path), base=base, length=length)
        fs.setattr('/', mode=0o755, uid=0, gid=0)
        copier = tools.Copier(fs)
        rino, rinode = fs.begin_dir(lib.ROOT_INO, 0o755, 0, 0)
        print('[android] copying Android onto the disk', flush=True)
        copier.copy_dir(sysfs, lib.ROOT_INO, rino, rinode, lib.ROOT_INO, overrides={b'vendor': (venfs, lib.ROOT_INO)}, skip=(b'lost+found',))
        fs.add_entry(lib.ROOT_INO, b'rootfs', rino, 2)
        root = fs.read_inode(lib.ROOT_INO); root.links += 1; fs.write_inode(lib.ROOT_INO, root)
        fs.put_bytes(tools.WAYDROID_PROP_MULTI, 'rootfs/vendor/waydroid.prop', 0o644, 0, 0)
        tools.patch(fs, log=lambda line: None, multi_window=True, prefix='rootfs')
        put_session(fs, data)
        if store_data: put_store(fs, store_data)
        record = {'made': time.strftime('%Y-%m-%d %H:%M:%S'), 'system': Path(system).name, 'vendor': Path(vendor).name,
                  'android': build_fingerprint(fs), 'files': copier.stats['files'], 'bytes': copier.stats['bytes']}
        fs.put_bytes((json.dumps(record, indent=1) + '\n').encode(), RECORD_GUEST, 0o644, 0, 0)
        fs.close(backups=True)
        sysfs.f.close(); venfs.f.close()
        gd.extend_sparse(path, size)
        gd.write_gpt(path, total, first, last, uuid.uuid4(), uuid.uuid4())
        checker = lib.Checker(str(path), base=base)
        errors = checker.run(); checker.fs.f.close()
        if errors: raise SystemExit('self-check of the new Android disk failed: ' + '; '.join(errors[:5]))
    except BaseException as error:
        import gc, traceback
        traceback.clear_frames(error.__traceback__); gc.collect()   # a half-made volume object still holds the file open
        try:
            if made: path.unlink()
        except OSError: pass
        raise
    finally:
        for s in sources: s.close()
        try: scratch.rmdir()   # empty again: the extracted images were removed above
        except OSError: pass
    print('[android] made %s in %.0f s: %s, occupying %s on this PC (Android %s)' % (path, time.time() - t0, gd.human(length),
                                                                                gd.human(gd.allocated(path)), record['android'] or '?'))
    print('[android] it is attached at the next start of NexusOS (build.py desktop); the system disk needs android_install.py once')
    return path


def update(path, session=None):
    data = session_bytes(session)
    lib, fs = open_volume(path, write=True)
    try:
        tools = image_tools()
        changed = tools.patch(fs, log=lambda line: None, multi_window=True, prefix='rootfs')
        put_session(fs, data)
    finally:
        fs.close()
    print('[android] %s: android-session updated%s' % (path, ', ' + ', '.join('/' + c for c in changed) if changed else ''))
    return 0


def store(path, apk=None):
    data = fdroid_bytes(apk)
    lib, fs = open_volume(path, write=True)
    try: put_store(fs, data)
    finally: fs.close()
    print('[android] %s: the F-Droid app store installs after Android\'s next start (%d bytes, signed by F-Droid)' % (path, len(data)))
    return 0


def info(path):
    lib, fs = open_volume(path, write=False)
    try:
        sb = fs.sb; total, free = sb.blocks_count * gd.BLOCK, sb.free_blocks * gd.BLOCK
        ino = fs.lookup(RECORD_GUEST)
        record = json.loads(bytes(fs.read_file(fs.read_inode(ino)))) if ino is not None else {}
        sino = fs.lookup(SESSION_GUEST); session = fs.read_inode(sino) if sino is not None else None
        data_ino = fs.lookup('rootfs/data/app')
        apps = sum(1 for name, _, kind in fs.dir_entries(data_ino) if name not in (b'.', b'..')) if data_ino is not None else 0
        print('android disk %s' % path)
        print('size         %s (%s used, %s free)' % (gd.human(total), gd.human(total - free), gd.human(free)))
        print('on this PC   %s' % gd.human(gd.allocated(path)))
        print('android      %s' % (record.get('android') or '?'))
        print('images       %s + %s' % (record.get('system', '?'), record.get('vendor', '?')))
        print('session      %s' % ('%o uid %d gid %d, %d bytes' % (session.mode & 0o7777, session.uid, session.gid, session.size) if session else 'MISSING'))
        print('user apps    %d' % apps)
        print('app store    %s' % ('F-Droid (installed after Android starts)' if fs.lookup(PREINSTALL_GUEST + '/F-Droid.apk') is not None else 'none (android-disk store adds F-Droid)'))
    finally:
        fs.f.close()
    return 0


def check(path):
    path = Path(path)
    if not path.is_file(): raise SystemExit('no Android disk at %s' % path)
    if gd.in_use(path): raise SystemExit('the Android disk is in use (NexusOS is running?): shut NexusOS down first')
    try: base, _ = volume(path)
    except (ValueError, OSError, struct.error) as error: print('[android] %s: %s' % (path, error)); return 1
    lib = gd.ext4lib()
    try:
        checker = lib.Checker(str(path), base=base); errors = checker.run()
    except Exception as error:   # noqa: BLE001 - any parse failure of a damaged volume is the answer
        print('[android] %s: the ext4 volume cannot be read: %s' % (path, error)); return 1
    for line in errors[:100]: print('ERROR:', line)
    print('[android] %s: %s' % (path, 'CLEAN' if not errors else '%d ERRORS' % len(errors)))
    return 1 if errors else 0


def launcher_options(legacy=False, path=None, say=print):
    """QEMU options that attach the Android disk, or [] (one line saying why). Nothing here may stop the system from
    starting; without a disk nothing is said (Android is optional)."""
    path = Path(path) if path else default_path()
    try:
        if not path.is_file(): return []
        if gd.in_use(path):
            say('[android] %s is open in another program: not attached in this session' % path); return []
        try: volume(path)
        except (ValueError, OSError, struct.error) as error:
            say('[android] %s is not an Android disk (%s): not attached' % (path, error)); return []
        try:
            if gd.read_only(path): raise PermissionError('read-only attribute')
            with open(path, 'r+b'): pass
        except OSError as error:
            say('[android] %s cannot be written on this PC (%s): not attached' % (path, error)); return []
        name = str(path).replace(',', ',,')
        if legacy: return ['-drive', 'format=raw,if=ide,index=2,file=%s' % name]
        return ['-drive', 'if=none,id=android,format=raw,file=%s' % name, '-device', 'nvme,serial=nexus-android,drive=android']
    except OSError as error:
        say('[android] %s cannot be used (%s): not attached' % (path, error)); return []


def main(argv):
    parser = argparse.ArgumentParser(prog='android_disk.py', description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--disk', type=Path, help='the image file (default: the NEXUS_ANDROID_DISK setting, else out/android64.img)')
    commands = parser.add_subparsers(dest='command', required=True)
    p = commands.add_parser('create'); p.add_argument('--size', default='16G'); p.add_argument('--system', required=True)
    p.add_argument('--vendor', required=True); p.add_argument('--session', help='the static android-session (default out/android_session.elf)')
    p.add_argument('--store', nargs='?', const='download', help='add the F-Droid app store (downloaded, or this F-Droid.apk)')
    p = commands.add_parser('update'); p.add_argument('--session')
    p = commands.add_parser('store'); p.add_argument('--apk', help='F-Droid.apk already downloaded (default: download it from f-droid.org)')
    commands.add_parser('info'); commands.add_parser('check'); commands.add_parser('path')
    options = parser.parse_args(argv)
    path = options.disk or default_path()
    if gd.nexus_user_disk(path): raise SystemExit('refusing %s: that is the system disk' % path)
    if options.command == 'create':
        size = gd.parse_size(options.size)
        if size < MIN_SIZE: raise SystemExit('size: at least 6G (Android itself takes about 3 GiB)')
        create(path, size, options.system, options.vendor, options.session, options.store); return 0
    if options.command == 'update': return update(path, options.session)
    if options.command == 'store': return store(path, options.apk)
    if options.command == 'path': print(path); return 0
    if options.command == 'info': return info(path)
    if options.command == 'check': return check(path)
    return 2


def build_py(argv):
    """`build.py android-disk ...` (argv = everything after build.py)."""
    if len(argv) < 2 or argv[1] not in ('create', 'update', 'store', 'info', 'check', 'path'):
        raise SystemExit('usage: build.py android-disk create --system SYSTEM --vendor VENDOR [--size 16G] [--store] | update | store [--apk FILE] | info | check | path')
    return main(argv[1:])


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
