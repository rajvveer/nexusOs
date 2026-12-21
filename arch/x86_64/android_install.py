#!/usr/bin/env python3
"""Android apps on NexusOS, the system side: what the SYSTEM disk needs so that the Android disk is mounted.

    python -I arch/x86_64/android_install.py install DISK.img [--i-am-the-lead]
    python -I arch/x86_64/android_install.py uninstall DISK.img [--i-am-the-lead]
    python -I arch/x86_64/android_install.py status DISK.img

What it puts on a FAT32 desktop disk, recorded in /nexus/android-installed.json (idempotent; `uninstall` takes back
exactly what an install added): the folder /android (the mount point) and one line in /etc/fstab:
    LABEL=nexus-android /android ext4 defaults,nofail,noatime 0 2
The kernel mounts the Android disk (android_disk.py; attached by build.py desktop when its file exists) there at boot,
and Aurora starts /android/nexus/bin/android-session at login when it is there (desktop.c android_session_boot):
Android's apps are then in Launchpad and Spotlight. `nofail`: without the disk nothing is said and nothing waits, and
the desktop has no Android. Everything of Android itself (about 3 GiB, and the apps' data) is on the Android disk; this
installer adds a few bytes to the system disk. An existing /etc/fstab keeps every other line (the games disk's, swap).

install refuses the launcher's installed desktop disk (<tree>/arch/x86_64/out/desktop64.img: the user's data) unless
--i-am-the-lead is given. The image is edited in place: never run it while that disk is booted.
"""
from pathlib import Path
import argparse
import importlib.util
import json
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
RECORD = 'nexus/android-installed.json'
MOUNT_POINT = 'android'
FSTAB = 'etc/fstab'
FSTAB_LINE = 'LABEL=nexus-android /android ext4 defaults,nofail,noatime 0 2'


def _module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec); spec.loader.exec_module(value); return value


gp = _module('android_install_gameplay', HERE / 'gameplay_install.py')   # Disk (FAT32 reads), guard, edit, fstab helpers
InstallError = gp.InstallError


def log(*args): print('[android]', *args, flush=True)


def status(disk):
    d = gp.Disk(disk, readonly=True)
    try:
        raw = d.read(RECORD); record = json.loads(raw) if raw else None
        fstab = d.read(FSTAB)
        line = bool(fstab is not None and FSTAB_LINE in gp.fstab_lines(fstab.decode('utf-8', 'replace')))
        return record, line, d.directory(MOUNT_POINT) is not None
    finally: d.close()


def install(disk, lead=False):
    gp.guard(disk, lead)
    arguments = ['fatput', str(disk)]; done = []; scratch = Path(tempfile.mkdtemp(prefix='android-install-'))
    d = gp.Disk(disk, readonly=True)
    try:
        raw = d.read(RECORD); old = json.loads(raw) if raw else {}
        storage = dict(old.get('storage') or {})
        listing = d.directory(MOUNT_POINT)
        if listing is None: arguments += ['mkdir', MOUNT_POINT]; storage['created_dir'] = True; done.append('/' + MOUNT_POINT)
        elif listing and not storage.get('created_dir'): log('note: /%s on the disk is not empty (%d entries); they are hidden while the Android disk is mounted' % (MOUNT_POINT, len(listing)))
        current = d.read(FSTAB); text = current.decode('utf-8', 'replace') if current is not None else ''
        mounts = gp.fstab_mounts(text, '/' + MOUNT_POINT)
        if FSTAB_LINE not in gp.fstab_lines(text):
            if mounts: raise InstallError('/etc/fstab on the disk already mounts something at /%s (%s): not changed' % (MOUNT_POINT, mounts[0].strip()))
            new = text + ('' if not text or text.endswith('\n') else '\n') + FSTAB_LINE + '\n'
            host = scratch / 'fstab'; host.write_bytes(new.encode('utf-8'))
            arguments += ['put', str(host), FSTAB]; storage['created_fstab'] = storage.get('created_fstab', current is None); done.append('/etc/fstab line')
        storage['fstab_line'] = FSTAB_LINE
        record = {'installer': 'android_install.py', 'installed': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()), 'storage': storage}
    finally: d.close()
    staged = scratch / 'record.json'; staged.write_text(json.dumps(record, indent=1) + '\n')
    arguments += ['put', str(staged), RECORD]
    gp.edit(disk, arguments)
    for leftover in scratch.iterdir(): leftover.unlink()
    scratch.rmdir()
    log('installed on %s: %s' % (disk, ', '.join(done) or 'everything was there already'))
    return 0


def uninstall(disk, lead=False):
    gp.guard(disk, lead); arguments = ['fatput', str(disk)]; removed = []; scratch = Path(tempfile.mkdtemp(prefix='android-install-'))
    d = gp.Disk(disk, readonly=True)
    try:
        raw = d.read(RECORD)
        if not raw: log('nothing of android_install.py is on', disk); scratch.rmdir(); return 0
        storage = json.loads(raw).get('storage') or {}
        current = d.read(FSTAB)
        if current is not None and storage.get('fstab_line'):
            lines = gp.fstab_lines(current.decode('utf-8', 'replace'))
            if storage['fstab_line'] in lines:
                rest = '\n'.join(line for line in lines if line != storage['fstab_line'])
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
    gp.edit(disk, arguments)
    for leftover in scratch.iterdir(): leftover.unlink()
    scratch.rmdir()
    log('removed from %s: %s' % (disk, ', '.join(removed) or 'nothing'))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('action', choices=('install', 'uninstall', 'status')); ap.add_argument('disk')
    ap.add_argument('--i-am-the-lead', action='store_true', help='allow the launcher\'s installed desktop disk')
    a = ap.parse_args(argv)
    try:
        disk = Path(a.disk).resolve()
        if a.action == 'install': return install(disk, a.i_am_the_lead)
        if a.action == 'uninstall': return uninstall(disk, a.i_am_the_lead)
        gp.guard(disk, a.i_am_the_lead)
        record, line, folder = status(disk)
        log('disk %s: /android folder %s, /etc/fstab line %s, %s' % (disk, 'present' if folder else 'ABSENT', 'present' if line else 'ABSENT',
                                                                     'installed ' + record.get('installed', '?') if record else 'not installed'))
        return 0
    except InstallError as error:
        print('android_install: ' + str(error), file=sys.stderr); return 1


if __name__ == '__main__':
    sys.exit(main())
