#!/usr/bin/env python3
"""Windows games on NexusOS, the play side: what the SYSTEM disk needs so that games have room and a place.

    python -I arch/x86_64/gameplay_install.py install DISK.img [--only storage,tools,certs] [--cache DIR] [--i-am-the-lead]
    python -I arch/x86_64/gameplay_install.py uninstall DISK.img [--i-am-the-lead]
    python -I arch/x86_64/gameplay_install.py status DISK.img

What it puts on a FAT32 desktop disk, recorded in /nexus/gameplay-installed.json (idempotent; `uninstall` takes back
exactly what an install added):
  storage   the folder /games (the mount point of the games disk) and one line in /etc/fstab:
                LABEL=nexus-games /games ext4 defaults,nofail,noatime 0 2
            The kernel mounts the games disk there at boot when the launcher attached one (games_disk.py; the kernel
            needs the ext4 mount type of ext4_mount.c). `nofail`: without the disk nothing is said and nothing waits.
            An existing /etc/fstab keeps every other line (the swap file line of swap_tools.py, the user's own).
  tools     the files of gameplay-lock.json's "files" list (helper scripts of the games path), each with size + SHA-256.
  certs     /etc/ssl/certs/ca-certificates.crt: every certificate of Debian's pinned ca-certificates package
            (base-lock.json) in one file, as update-ca-certificates writes it (about 220 KiB). A FAT32 desktop disk had
            no CA certificates at all (Chrome and Firefox bring their own), so Wine's crypt32 had an empty root store
            and no Windows program could make an HTTPS connection: Steam's updater ended with "http error 0".
            A bundle that is on the disk already and is not this installer's is left alone.
The games themselves, the Wine prefix /games/wine and whatever installers write live on the games disk, not here: this
installer adds a few KiB to the system disk.

install refuses the launcher's installed desktop disk (<tree>/arch/x86_64/out/desktop64.img: the user's data) unless
--i-am-the-lead is given; it replaces only files that are absent, its own, or recorded by an earlier install.
The image is edited in place (no copy of the image is made): never run it while that disk is booted.
"""
from pathlib import Path
import argparse
import hashlib
import importlib.util
import json
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
LOCK = HERE / 'gameplay-lock.json'
RECORD = 'nexus/gameplay-installed.json'
MOUNT_POINT = 'games'
FSTAB = 'etc/fstab'
FSTAB_LINE = 'LABEL=nexus-games /games ext4 defaults,nofail,noatime 0 2'
COMPONENTS = ('storage', 'tools', 'certs')
CERTS_GUEST = 'etc/ssl/certs/ca-certificates.crt'


class InstallError(Exception):
    pass


def log(*args): print('[gameplay]', *args, flush=True)
def sha256(data): return hashlib.sha256(data).hexdigest()


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec); spec.loader.exec_module(value); return value


def lock():
    """gameplay-lock.json: {"files": {guest path: {"source": tree path, "bytes": n, "sha256": hex, "licence": text}}}."""
    return json.loads(LOCK.read_text(encoding='utf-8')) if LOCK.is_file() else {'files': {}}


def build_certs(cache=None):
    """(the CA bundle, a description): Debian's pinned ca-certificates package (base-lock.json), its Mozilla certificates
    in name order in one PEM file - what update-ca-certificates makes of them on a Debian system."""
    wi = module('gameplay_wine_install', HERE / 'wine_install.py')
    entry = next(e for e in json.loads((HERE / 'base-lock.json').read_text(encoding='utf-8'))['packages'] if e['name'] == 'ca-certificates')
    if cache is None: cache = module('gameplay_nexus_paths_cache', HERE / 'nexus_paths.py').cache('base')
    try: deb = wi.fetch_package(entry, Path(cache))
    except wi.InstallError as error: raise InstallError(str(error))
    certificates = {}
    with wi.ai.open_payload(dict(entry, kind='deb'), deb) as archive:
        for member in archive:
            name = wi.ai.safe_member(member.name)
            if member.isfile() and name.startswith('usr/share/ca-certificates/mozilla/') and name.endswith('.crt'):
                data = archive.extractfile(member).read()
                if b'-----BEGIN CERTIFICATE-----' not in data: raise InstallError('%s in %s is not a PEM certificate' % (name, deb.name))
                certificates[name] = data if data.endswith(b'\n') else data + b'\n'
    if len(certificates) < 100: raise InstallError('%s has only %d certificates' % (deb.name, len(certificates)))
    bundle = b''.join(data for _, data in sorted(certificates.items()))
    return bundle, {'package': 'ca-certificates', 'version': entry['version'], 'deb_sha256': entry['sha256'], 'certificates': len(certificates)}


def tool_files():
    """{guest: (host path, sha256, bytes)} of the lock's files, each checked against its pin."""
    out = {}
    for guest, entry in lock().get('files', {}).items():
        host = ROOT / entry['source']
        if not host.is_file(): raise InstallError('%s (for /%s) is not in the tree' % (entry['source'], guest))
        data = host.read_bytes().replace(b'\r\n', b'\n') if entry.get('text') else host.read_bytes()
        if len(data) != entry['bytes'] or sha256(data) != entry['sha256']:
            raise InstallError('%s does not match gameplay-lock.json (run: gameplay_install.py lock)' % entry['source'])
        out[guest] = (host, sha256(data), len(data), bool(entry.get('text')))
    return out


def make_lock():
    """Re-pin the lock's files from the tree (after editing one of them)."""
    data = lock()
    for guest, entry in data.get('files', {}).items():
        raw = (ROOT / entry['source']).read_bytes()
        if entry.get('text'): raw = raw.replace(b'\r\n', b'\n')
        entry['bytes'] = len(raw); entry['sha256'] = sha256(raw)
    LOCK.write_text(json.dumps(data, indent=1) + '\n', encoding='utf-8', newline='\r\n')
    log('pinned %d file(s) in %s' % (len(data.get('files', {})), LOCK))


class Disk:
    def __init__(self, path, readonly=False):
        self.fatput = module('gameplay_fatput', ROOT / 'userland/fatput.py'); self.fs = self.fatput.Fat32(str(path), readonly=readonly)

    def close(self): self.fs.close()

    def read(self, guest):
        """The file's bytes, or None when it is not there."""
        parts = guest.strip('/').split('/')
        try: directory = self.fs.lookup_dir(parts[:-1])
        except BaseException: return None   # noqa: BLE001 - fatput raises SystemExit for a missing folder
        found = self.fs.find_name(directory, parts[-1])
        if not found or found[2][11] & 0x10: return None
        r = found[2]; first = int.from_bytes(r[20:22], 'little') << 16 | int.from_bytes(r[26:28], 'little')
        return self.fs.read_chain(first, int.from_bytes(r[28:32], 'little'))

    def directory(self, guest):
        """None: absent; else the names in the folder (without '.' and '..')."""
        parts = guest.strip('/').split('/')
        try:
            parent = self.fs.lookup_dir(parts[:-1]); found = self.fs.find_name(parent, parts[-1])
            if not found: return None
            if not found[2][11] & 0x10: raise InstallError('/%s on the disk is a file, not a folder' % guest)
            return [name for name, *_ in self.fs.named_entries(self.fs.lookup_dir(parts)) if name not in ('.', '..')]
        except InstallError: raise
        except BaseException: return None   # noqa: BLE001

    def free(self): return sum(1 for c in range(2, self.fs.nclusters + 2) if self.fs.fat_get(c) == 0) * self.fs.cl_bytes


def guard(disk, lead):
    paths = module('gameplay_nexus_paths', HERE / 'nexus_paths.py')
    if paths.is_user_disk(disk) and not lead:
        raise InstallError('refusing %s: that is the launcher\'s installed desktop disk with the user\'s data (the lead passes --i-am-the-lead)' % disk)
    if not Path(disk).is_file(): raise InstallError('no such disk image: %s' % disk)


def fstab_lines(text):
    return text.replace('\r\n', '\n').split('\n')


def fstab_mounts(text, point='/games'):
    """The non-comment lines of an fstab that mount at `point`."""
    out = []
    for line in fstab_lines(text):
        fields = line.split('#', 1)[0].split()
        if len(fields) >= 2 and fields[1].rstrip('/') == point: out.append(line)
    return out


def edit(disk, arguments):
    if len(arguments) > 2 and module('gameplay_fatput_edit', ROOT / 'userland/fatput.py').edit(arguments) != 0: raise InstallError('fatput failed')


def status(disk):
    d = Disk(disk, readonly=True)
    try:
        raw = d.read(RECORD); record = json.loads(raw) if raw else None
        fstab = d.read(FSTAB); rows = []
        for guest, f in (record or {}).get('files', {}).items():
            data = d.read(guest); rows.append((guest, 'ok' if data is not None and sha256(data) == f['sha256'] else 'MISSING' if data is None else 'CHANGED', f['bytes']))
        line = bool(fstab is not None and FSTAB_LINE in fstab_lines(fstab.decode('utf-8', 'replace')))
        return record, rows, line, d.directory(MOUNT_POINT) is not None, d.free()
    finally: d.close()


def install(disk, lead=False, only=None, cache=None):
    guard(disk, lead)
    unknown = set(only or ()) - set(COMPONENTS)
    if unknown: raise InstallError('unknown component(s) %s (known: %s)' % (', '.join(sorted(unknown)), ', '.join(COMPONENTS)))
    parts = set(only or COMPONENTS); arguments = ['fatput', str(disk)]; done = []; scratch = Path(tempfile.mkdtemp(prefix='gameplay-'))
    d = Disk(disk, readonly=True)
    try:
        raw = d.read(RECORD); old = json.loads(raw) if raw else {}
        record = {'installer': 'gameplay_install.py', 'installed': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
                  'storage': old.get('storage'), 'files': dict(old.get('files', {})), 'certs': old.get('certs')}
        before = d.free()
        if 'storage' in parts:
            storage = dict(old.get('storage') or {})
            listing = d.directory(MOUNT_POINT)
            if listing is None: arguments += ['mkdir', MOUNT_POINT]; storage['created_dir'] = True; done.append('/' + MOUNT_POINT)
            elif listing and not storage.get('created_dir'): log('note: /%s on the disk is not empty (%d entries); they are hidden while the games disk is mounted' % (MOUNT_POINT, len(listing)))
            current = d.read(FSTAB); text = current.decode('utf-8', 'replace') if current is not None else ''
            mounts = fstab_mounts(text)
            if FSTAB_LINE not in fstab_lines(text):
                if mounts: raise InstallError('/etc/fstab on the disk already mounts something at /games (%s): not changed' % mounts[0].strip())
                new = text + ('' if not text or text.endswith('\n') else '\n') + FSTAB_LINE + '\n'
                host = scratch / 'fstab'; host.write_bytes(new.encode('utf-8'))
                arguments += ['put', str(host), FSTAB]; storage['created_fstab'] = current is None; done.append('/etc/fstab line')
            storage['fstab_line'] = FSTAB_LINE; record['storage'] = storage
        if 'certs' in parts:
            bundle, about = build_certs(cache); digest = sha256(bundle); current = d.read(CERTS_GUEST)
            ours = CERTS_GUEST in old.get('files', {}) and current is not None and sha256(current) == old['files'][CERTS_GUEST]['sha256']
            if current is not None and sha256(current) == digest:      # there already: ours only if an earlier install of ours put it
                if ours: record['files'][CERTS_GUEST] = {'sha256': digest, 'bytes': len(bundle)}; record['certs'] = about
            elif current is not None and not ours: log('note: /%s is on the disk already (%d bytes, not from this installer): left as it is' % (CERTS_GUEST, len(current)))
            else:
                host = scratch / 'ca-certificates.crt'; host.write_bytes(bundle)
                arguments += ['put', str(host), CERTS_GUEST]; record['files'][CERTS_GUEST] = {'sha256': digest, 'bytes': len(bundle)}; record['certs'] = about
                done.append('/%s (%d certificates)' % (CERTS_GUEST, about['certificates']))
        if 'tools' in parts:
            for guest, (host, digest, size, text) in tool_files().items():
                current = d.read(guest)
                if current is not None and sha256(current) == digest: record['files'][guest] = {'sha256': digest, 'bytes': size}; continue
                if current is not None and not (guest in old.get('files', {}) and sha256(current) == old['files'][guest]['sha256']):
                    raise InstallError('/%s exists on the disk and is not a file this installer put there: not replaced' % guest)
                if text: staged = scratch / ('f%d' % len(done)); staged.write_bytes(host.read_bytes().replace(b'\r\n', b'\n')); host = staged
                arguments += ['put', str(host), guest]; record['files'][guest] = {'sha256': digest, 'bytes': size}; done.append('/' + guest)
    finally: d.close()
    staged = scratch / 'record.json'; staged.write_text(json.dumps(record, indent=1) + '\n')
    arguments += ['put', str(staged), RECORD]
    edit(disk, arguments)
    for leftover in scratch.iterdir(): leftover.unlink()
    scratch.rmdir()
    d = Disk(disk, readonly=True)
    try: after = d.free()
    finally: d.close()
    log('installed on %s: %s' % (disk, ', '.join(done) or 'everything was there already'))
    log('disk space used by this install: %d bytes (%.3f MiB)' % (before - after, (before - after) / 2**20))
    return before - after


def uninstall(disk, lead=False):
    guard(disk, lead); arguments = ['fatput', str(disk)]; removed = []; scratch = Path(tempfile.mkdtemp(prefix='gameplay-'))
    d = Disk(disk, readonly=True)
    try:
        raw = d.read(RECORD)
        if not raw: log('nothing of gameplay_install.py is on', disk); scratch.rmdir(); return 0
        record = json.loads(raw); before = d.free()
        for guest, f in record.get('files', {}).items():
            data = d.read(guest)
            if data is None: continue
            if sha256(data) != f['sha256']: log('kept /%s: it is not the file that was installed' % guest); continue
            arguments += ['rm', guest]; removed.append('/' + guest)
        storage = record.get('storage') or {}
        current = d.read(FSTAB)
        if current is not None and storage.get('fstab_line'):
            lines = fstab_lines(current.decode('utf-8', 'replace'))
            if storage['fstab_line'] in lines:
                lines = [line for line in lines if line != storage['fstab_line']]
                rest = '\n'.join(lines)
                if not rest.strip() and storage.get('created_fstab'): arguments += ['rm', FSTAB]
                else:
                    host = scratch / 'fstab'; host.write_bytes((rest if rest.endswith('\n') or not rest else rest + '\n').encode('utf-8')); arguments += ['put', str(host), FSTAB]
                removed.append('/etc/fstab line')
        listing = d.directory(MOUNT_POINT)
        if storage.get('created_dir') and listing is not None:
            if listing: log('kept /%s: it is not empty' % MOUNT_POINT)
            else: arguments += ['rmdir', MOUNT_POINT]; removed.append('/' + MOUNT_POINT)
    finally: d.close()
    arguments += ['rm', RECORD]
    edit(disk, arguments)
    for leftover in scratch.iterdir(): leftover.unlink()
    scratch.rmdir()
    d = Disk(disk, readonly=True)
    try: after = d.free()
    finally: d.close()
    log('removed from %s: %s; %d bytes freed' % (disk, ', '.join(removed) or 'nothing', after - before))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('action', choices=('install', 'uninstall', 'status', 'lock')); ap.add_argument('disk', nargs='?')
    ap.add_argument('--i-am-the-lead', action='store_true', help='allow the launcher\'s installed desktop disk')
    ap.add_argument('--only', default='', help='install: only these components (%s; default all)' % ', '.join(COMPONENTS))
    ap.add_argument('--cache', type=Path, help='certs: where the pinned ca-certificates .deb is cached (default: the base cache of nexus_paths)')
    a = ap.parse_args(argv)
    try:
        if a.action == 'lock': make_lock(); return 0
        if not a.disk: ap.error(a.action + ' needs the disk image')
        disk = Path(a.disk).resolve()
        if a.action == 'install': install(disk, a.i_am_the_lead, [c for c in a.only.split(',') if c] if a.only else None, a.cache)
        elif a.action == 'uninstall': uninstall(disk, a.i_am_the_lead)
        else:
            guard(disk, a.i_am_the_lead)
            record, rows, line, folder, free = status(disk)
            log('disk %s: %.0f MiB free' % (disk, free / 2**20))
            log('  /games folder %s, /etc/fstab line %s' % ('present' if folder else 'ABSENT', 'present' if line else 'ABSENT'))
            if not record: log('gameplay is not installed')
            else:
                log('  installed', record.get('installed'))
                for guest, state, size in rows: log('  %-8s %9d  /%s' % (state, size, guest))
        return 0
    except InstallError as error:
        print('gameplay_install: ' + str(error), file=sys.stderr); return 1


if __name__ == '__main__':
    sys.exit(main())
