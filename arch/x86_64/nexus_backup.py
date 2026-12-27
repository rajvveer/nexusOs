#!/usr/bin/env python3
"""Versioned NexusOS backups on the host. Shut the VM down before backing up its disk."""
import argparse
from contextlib import contextmanager
from datetime import datetime, timezone
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import stat
import struct
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
BLOCK = 1 << 20
ZERO = bytes(BLOCK)
HASH = re.compile(r'[0-9a-f]{64}')
ID = re.compile(r'\d{8}T\d{12}Z-([0-9a-f]{64})')
HOME = '/home/nexus'
DOCUMENTS = HOME + '/Documents'
MAX_DOCUMENT = 64 << 20


def module(path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    obj = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(obj)
    return obj


def separate(*paths):
    roots = [p.resolve() for p in paths if p is not None]
    for i, p in enumerate(roots):
        for q in roots[:i]:
            if p == q or p in q.parents or q in p.parents:
                raise ValueError(f'paths must be separate: {p} and {q}')


def checked(path, directory=False):
    s = path.lstat()
    if (getattr(s, 'st_reparse_tag', 0) & 0x20000000 or
            not (stat.S_ISDIR if directory else stat.S_ISREG)(s.st_mode)):
        raise ValueError(f'unexpected file type or link: {path}')
    return s


def component(name):
    if (not name or name.endswith(('.', ' ')) or re.search(r'[\x00-\x1f<>:"/\\|?*]', name)
            or re.fullmatch(r'CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|(?:COM|LPT)[0-9¹²³]',
                            name.split('.')[0].rstrip().upper())):
        raise ValueError(f'unsafe or nonportable name: {name!r}')
    name.encode('utf-8')
    return name


def validate(data):
    if (not isinstance(data, dict) or data.get('version') != 1 or
            not isinstance(data.get('dirs'), list) or not isinstance(data.get('files'), list)):
        raise ValueError('invalid backup manifest')
    names = set()
    dirs = {''}

    def register(name):
        if not isinstance(name, str) or name.casefold() in names or name.rpartition('/')[0] not in dirs:
            raise ValueError(f'duplicate or invalid path: {name!r}')
        for part in name.split('/'):
            component(part)
        names.add(name.casefold())

    for name in data['dirs']:
        register(name)
        dirs.add(name)
    for item in data['files']:
        if not isinstance(item, dict):
            raise ValueError('invalid file record')
        register(item.get('path'))
        size, blocks = item.get('size'), item.get('blocks')
        if (type(size) is not int or size < 0 or not isinstance(blocks, list)
                or len(blocks) != (size + BLOCK - 1) // BLOCK or
                any(b is not None and (not isinstance(b, str) or not HASH.fullmatch(b)) for b in blocks)):
            raise ValueError('invalid file length or block digest')


def prepare(repo):
    repo.mkdir(mode=0o700, parents=True, exist_ok=True)
    checked(repo, True)
    for name in ['objects', 'snapshots']:
        folder = repo / name
        folder.mkdir(mode=0o700, exist_ok=True)
        checked(folder, True)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def publish(path, data):
    """Make a complete object visible in one rename. Never silently repair a damaged backup."""
    if os.path.lexists(path):
        if checked(path).st_size != len(data) or path.read_bytes() != data:
            raise ValueError(f'object conflict or corruption: {path}')
        return
    with tempfile.NamedTemporaryFile(dir=path.parent, suffix='.part', delete=False) as f:
        temp = Path(f.name)
        try:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        except BaseException:
            f.close()
            temp.unlink(missing_ok=True)
            raise
    try:
        temp.replace(path)
    finally:
        temp.unlink(missing_ok=True)


def snapshots(repo):
    checked(repo, True)
    checked(repo / 'snapshots', True)
    checked(repo / 'objects', True)
    ids = []
    for entry in (repo / 'snapshots').iterdir():
        if entry.suffix == '.json':
            if not ID.fullmatch(entry.stem):
                raise ValueError(f'unrecognized snapshot: {entry.name}')
            ids.append(entry.stem)
    return sorted(ids)


def manifest(repo, key):
    checked(repo, True)
    checked(repo / 'snapshots', True)
    checked(repo / 'objects', True)
    match = ID.fullmatch(key)
    if not match:
        raise ValueError('invalid snapshot ID')
    path = repo / 'snapshots' / (key + '.json')
    checked(path)
    raw = path.read_bytes()
    if digest(raw) != match[1]:
        raise ValueError(f'manifest checksum mismatch: {key}')
    data = json.loads(raw)
    validate(data)
    if encode(data) != raw:
        raise ValueError('noncanonical backup manifest')
    return data


def read_block(repo, key, size):
    obj = repo / 'objects' / key
    if checked(obj).st_size != size:
        raise ValueError(f'wrong object size: {key}')
    raw = obj.read_bytes()
    if digest(raw) != key:
        raise ValueError(f'object checksum mismatch: {key}')
    return raw


def blocks(item):
    for i, key in enumerate(item['blocks']):
        yield key, min(BLOCK, item['size'] - i * BLOCK)


def encode(data):
    return json.dumps(data, sort_keys=True, separators=(',', ':')).encode()


def verify(repo, ids, cloud=None):
    """Check each referenced object once. Sync only complete snapshots, objects first."""
    if not ids:
        raise ValueError('no snapshots')
    if cloud:
        separate(repo, cloud)
        prepare(cloud)
    seen = set()
    for key in ids:
        data = manifest(repo, key)
        for item in data['files']:
            for block, size in blocks(item):
                if block is not None and (block, size) not in seen:
                    raw = read_block(repo, block, size)
                    if cloud:
                        publish(cloud / 'objects' / block, raw)
                    seen.add((block, size))
        if cloud:
            publish(cloud / 'snapshots' / (key + '.json'), encode(data))


@contextmanager
def locked_reader(path):
    """Hold a read-only handle through the entire scan of this file."""
    if os.name == 'nt':
        import ctypes
        from ctypes import wintypes
        import msvcrt
        kernel = ctypes.WinDLL('kernel32', use_last_error=True)
        kernel.CreateFileW.restype = wintypes.HANDLE
        kernel.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
                                       wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
        # GENERIC_READ, FILE_SHARE_READ only. The guest readers can reopen it, a writer cannot.
        handle = kernel.CreateFileW(str(path), 0x80000000, 1, None, 3, 0x80, None)
        if handle == wintypes.HANDLE(-1).value:
            raise OSError(f'cannot read {path}, stop the VM and close writers: {ctypes.WinError(ctypes.get_last_error())}')
        stream = os.fdopen(msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY), 'rb')
    else:
        import fcntl
        stream = os.fdopen(os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK), 'rb')
    with stream:
        if os.name != 'nt':
            # QEMU can use shared OFD byte locks. Shared lockf alone
            # would be compatible with those, even on writable images.
            if sys.platform.startswith('linux') and Path('/proc/locks').exists():
                info = os.fstat(stream.fileno())
                ident = f'{os.major(info.st_dev):02x}:{os.minor(info.st_dev):02x}:{info.st_ino}'
                with open('/proc/locks') as locks:
                    if any(ident in line.split() for line in locks):
                        raise OSError(f'file locked, stop the VM and close writers: {path}')
            fcntl.flock(stream, fcntl.LOCK_SH | fcntl.LOCK_NB)
            fcntl.lockf(stream, fcntl.LOCK_SH | fcntl.LOCK_NB)
        yield stream


def inventory(source):
    rows = {}

    def walk(path, name):
        folder = path.is_dir()
        s = checked(path, folder)
        rows[name] = (folder, s.st_dev, s.st_ino, s.st_mtime_ns, s.st_ctime_ns, s.st_size)
        if folder:
            for child in sorted(path.iterdir()):
                walk(child, (name + '/' if name else '') + component(child.name))

    walk(source, '' if source.is_dir() else component(source.name))
    return rows


def documents(path, stream, dirs, add_file):
    """Read the desktop account's Documents directory only, without mounting the image."""
    def visit(name, raw):
        if raw is None:
            dirs.append(name)
        else:
            add_file(name, io.BytesIO(raw), len(raw))

    guest_folders(path, stream, [DOCUMENTS.rsplit('/', 1)[1]], visit)


def guest_folders(path, stream, folders, visit, *, missing_ok=False):
    """Visit selected desktop folders in parent-first order. None denotes a directory."""
    libdir = HERE.parents[1] / 'userland'
    ext = module(libdir / 'ext4lib.py')
    size = os.fstat(stream.fileno()).st_size
    if size < 4096:
        raise ValueError('image too small')
    try:
        ext.find_partition(stream, size)
    except ValueError:
        fs = module(libdir / 'fatput.py').Fat32(str(path), readonly=True)
        is_ext = False
    else:
        fs = ext.Ext4(str(path))
        is_ext = True

    def entries(node):
        if is_ext:
            inode = fs.read_inode(node)
            if not stat.S_ISDIR(inode.mode):
                raise ValueError('expected a guest folder')
            for raw, ino, _ in fs.dir_entries(node, inode):
                if raw in (b'.', b'..'):
                    continue
                child = fs.read_inode(ino)
                if stat.S_ISDIR(child.mode):
                    yield raw.decode(), ino, None
                elif stat.S_ISREG(child.mode):
                    if child.size > MAX_DOCUMENT:
                        raise ValueError('document exceeds 64 MiB, back up the entire image')
                    yield raw.decode(), None, fs.read_file(child)
                else:
                    raise ValueError('unsupported link or special file in personal files')
        else:
            for name, _, _, entry, _ in fs.named_entries(node):
                if name in ('.', '..'):
                    continue
                first = int.from_bytes(entry[20:22], 'little') << 16 | int.from_bytes(entry[26:28], 'little')
                if entry[11] & 0x10:
                    yield name, first, None
                else:
                    if entry[12] & 0xE0 == 0xA0 and entry[12] & 7:  # kernel/fat32.c native kinds
                        raise ValueError('unsupported link or special file in personal files')
                    length = int.from_bytes(entry[28:32], 'little')
                    if length > MAX_DOCUMENT:
                        raise ValueError('document exceeds 64 MiB, back up the entire image')
                    data = fs.read_chain(first, length)
                    if len(data) != length:
                        raise ValueError('short FAT file')
                    yield name, None, data

    visited = set()

    def walk(node, name):
        if not node or node in visited:
            raise ValueError(f'missing or cyclic directory: {name}')
        visited.add(node)
        visit(name, None)
        for part, subdir, raw in entries(node):
            child = name + '/' + component(part)
            if subdir is not None:
                walk(subdir, child)
            else:
                visit(child, raw)

    try:
        if is_ext:
            journal = fs.sb.compat & ext.COMPAT_HAS_JOURNAL
            js = ext.journal_super(fs) if journal else None
            if fs.sb.incompat & ext.INCOMPAT_RECOVER or (journal and (not js or js['start'])):
                raise ValueError('guest journal requires recovery, boot and shut down NexusOS cleanly first')
        parts = HOME.strip('/').split('/')
        parent = fs.lookup(HOME) if is_ext else fs.lookup_dir(parts)
        if not parent or (is_ext and not stat.S_ISDIR(fs.read_inode(parent).mode)):
            raise ValueError('missing guest home directory')
        for folder in folders:
            component(folder)
            if is_ext:
                root = fs.lookup(HOME + '/' + folder)
            else:
                root = fs.lookup_dir(parts + [folder]) if fs.find_name(parent, folder) else None
            if root is None and missing_ok:
                continue
            walk(root, folder)
        return is_ext
    finally:
        fs.f.close()


def create(source, repo, guest=False):
    separate(source, repo)
    rows = inventory(source)
    if guest and '' in rows:
        raise ValueError('--documents needs a single guest image')
    prepare(repo)
    dirs, files, saved = [], [], set()

    def add_file(name, stream, size):
        keys = []
        remaining = size
        while remaining:
            length = min(BLOCK, remaining)
            raw = stream.read(length)
            if len(raw) != length:
                raise ValueError(f'source changed during backup: {name}')
            key = None if raw == ZERO[:length] else digest(raw)
            if key and key not in saved:
                publish(repo / 'objects' / key, raw)
                saved.add(key)
            keys.append(key)
            remaining -= length
        files.append(dict(path=name, size=size, blocks=keys))

    for name, row in rows.items():
        if row[0]:
            if name:
                dirs.append(name)
            continue
        path = source / name if '' in rows else source
        with locked_reader(path) as stream:
            if guest:
                try:
                    documents(path, stream, dirs, add_file)
                except SystemExit as error:
                    # fatput uses SystemExit for missing folders. Keep watch running.
                    raise ValueError(str(error)) from error
            else:
                add_file(name, stream, row[-1])
    if rows != inventory(source):
        raise ValueError('source changed during backup, retry after closing writers')
    data = dict(version=1, dirs=sorted(dirs), files=sorted(files, key=lambda f: f['path']))
    validate(data)
    raw = encode(data)
    checksum = digest(raw)
    old = snapshots(repo)
    if old and old[-1].endswith('-' + checksum):
        manifest(repo, old[-1])
        return old[-1]
    key = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S%fZ-') + checksum
    publish(repo / 'snapshots' / (key + '.json'), raw)
    return key


def restore(repo, key, dest):
    separate(repo, dest)
    if os.path.lexists(dest):
        raise ValueError('choose a new restore directory')
    data = manifest(repo, key)
    dest.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as temporary:
        stage = Path(temporary)
        for name in data['dirs']:
            (stage / name).mkdir(mode=0o700)
        for item in data['files']:
            with (stage / item['path']).open('xb') as f:
                if os.name == 'nt' and None in item['blocks']:
                    module(HERE.parents[1] / 'userland' / 'ext4lib.py').sparse_file(f)
                for block, size in blocks(item):
                    if block is None:
                        f.seek(size, os.SEEK_CUR)
                    else:
                        f.write(read_block(repo, block, size))
                f.truncate(item['size'])
        if os.path.lexists(dest):
            raise ValueError('restore directory appeared during restore')
        stage.rename(dest)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    for cmd, help_text in [('create', 'save a file, folder or stopped image'),
                           ('watch', 'repeat backups in the foreground until Ctrl+C'),
                           ('list', 'show snapshot IDs in UTC order'),
                           ('verify', 'check hashes of all or one snapshot'),
                           ('restore', 'restore into a new directory'),
                           ('sync', 'copy verified history to another local folder')]:
        p = sub.add_parser(cmd, help=help_text)
        p.add_argument('--repo', type=Path, required=True)
        if cmd in ('create', 'watch'):
            p.add_argument('--source', type=Path, required=True)
            p.add_argument('--documents', action='store_true', help=f'only {DOCUMENTS} inside an offline image')
        if cmd in ('create', 'watch', 'sync'):
            p.add_argument('--cloud', type=Path, required=cmd == 'sync',
                           help='separate local sync directory, copies unencrypted data')
        if cmd == 'watch':
            p.add_argument('--interval', type=int, default=3600, help='seconds between scans (default 3600)')
        if cmd in ('restore', 'verify'):
            p.add_argument('--snapshot', help='snapshot ID (default latest for restore, all for verify)')
        if cmd == 'restore':
            p.add_argument('--dest', type=Path, required=True)
    args = parser.parse_args(argv)
    cmd, repo = args.command, args.repo
    if cmd == 'watch' and args.interval <= 0:
        parser.error('interval must be positive')
    errors = (OSError, ValueError, struct.error, RecursionError)
    try:
        if cmd in ('create', 'watch'):
            separate(args.source, repo, args.cloud)
            while True:
                try:
                    key = create(args.source, repo, args.documents)
                    print('Saved', key, flush=True)
                    if args.cloud:
                        verify(repo, snapshots(repo), args.cloud)
                        print('Copied verified history to', args.cloud, flush=True)
                except errors as error:
                    if cmd != 'watch':
                        raise
                    print('Backup or sync failed, will retry:', error, file=sys.stderr, flush=True)
                if cmd != 'watch':
                    return 0
                time.sleep(args.interval)
        ids = snapshots(repo)
        if cmd == 'list':
            for key in ids:
                files = manifest(repo, key)['files']
                print(key, len(files), 'files,', sum(row['size'] for row in files), 'bytes')
        elif cmd == 'restore':
            if not ids:
                raise ValueError('no snapshots')
            key = args.snapshot or ids[-1]
            restore(repo, key, args.dest)
            print('Restored', key, 'to', args.dest)
        elif cmd == 'verify':
            verify(repo, [args.snapshot] if args.snapshot else ids)
            print('Verified', 1 if args.snapshot else len(ids), 'snapshot(s)')
        else:
            verify(repo, ids, args.cloud)
            print('Copied verified history to', args.cloud)
        return 0
    except errors as error:
        print('Backup error:', error, file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130


if __name__ == '__main__':
    sys.exit(main())
