#!/usr/bin/env python3
"""The NexusOS games disk: room for Windows games beside the small system disk.

One sparse image file on the host (it costs only what is stored in it), attached by `build.py desktop` / `chrome` as a
second disk whenever the file exists, mounted by the system at /games (kernel ext4 driver: journal, files over 4 GiB,
symbolic links, owners) and owned by the desktop user. Windows programs then live in the Wine prefix /games/wine, so
whatever an installer puts on C: lands on this disk. Without the file everything works as before on the system disk.

    python -I arch/x86_64/build.py games-disk create [--size 64G]     make the image (never overwrites one)
    python -I arch/x86_64/build.py games-disk info | check            size, free space, state | full consistency check
    python -I arch/x86_64/build.py games add PATH... [--as NAME] [--replace]
                                        copy an installer, an archive or a whole folder from this PC to /games/incoming
    python -I arch/x86_64/build.py games list [FOLDER]                what is in /games/incoming (or another folder)
    python -I arch/x86_64/build.py games remove NAME...               delete from /games/incoming
    python -I arch/x86_64/build.py games get NAME HOST_FOLDER         copy a file or folder of the disk back to this PC
(the same commands work as `python -I arch/x86_64/games_disk.py create|info|check|add|list|remove|get ...`; `--disk FILE`
names another image.) The image is edited only while NexusOS is not running: a running VM holds the file open and the
commands refuse. A VM that was closed while the disk was in use leaves a journal; it is replayed here before an edit,
exactly as the system replays it at the next start.

Where the file is: the setting NEXUS_GAMES_DISK (environment, or `nexus_paths.py set NEXUS_GAMES_DISK D:\\path\\games64.img`),
default arch/x86_64/out/games64.img next to the system disk.

Layout: a GPT with one partition (type Linux /home, name and ext4 label "nexus-games"): the kernel takes any ext4
volume typed Linux-filesystem / MBR 0x83 / whole-disk as a ROOT candidate, and this one must never be the root.
/incoming is what `games add` fills; /wine is the Wine prefix the system creates at the first Windows program.
"""
from pathlib import Path
import argparse
import importlib.util
import os
import stat
import struct
import sys
import time
import uuid
import zlib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SECTOR, BLOCK, MIB = 512, 4096, 1 << 20
LABEL = 'nexus-games'
LINUX_HOME = uuid.UUID('933AC7E1-2EB8-4F7F-9225-A0C2F1E6A1E0')
ENTRIES, ENTRY_SIZE = 128, 128
FIRST_LBA = 2048                       # the partition starts at 1 MiB; the last MiB holds the backup GPT
DESKTOP_UID = DESKTOP_GID = 1000
INCOMING = 'incoming'
MIN_SIZE, MAX_SIZE, DEFAULT_SIZE = 1 << 30, 2 << 40, 64 << 30
INODE_RATIO = 65536                    # one inode per 64 KiB: about a million files on 64 GiB


def _module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module); return module


def ext4lib():
    return _module('nexus_games_ext4lib', ROOT / 'userland' / 'ext4lib.py')


def default_path():
    paths = _module('nexus_games_paths', HERE / 'nexus_paths.py')
    return paths.games_disk() if hasattr(paths, 'games_disk') else Path(paths.setting('NEXUS_GAMES_DISK') or HERE / 'out' / 'games64.img')


def parse_size(text):
    text = text.strip().upper().removesuffix('B').removesuffix('I')
    units = {'M': MIB, 'G': 1 << 30, 'T': 1 << 40}
    try:
        value = int(float(text[:-1]) * units[text[-1]]) if text and text[-1] in units else int(text)
    except ValueError:
        raise SystemExit('size: a number with M, G or T, such as 64G')
    value -= value % MIB
    if not MIN_SIZE <= value <= MAX_SIZE: raise SystemExit('size: between 1G and 2T')
    return value


def human(count):
    for unit, size in (('GiB', 1 << 30), ('MiB', MIB), ('KiB', 1024)):
        if count >= size: return '%.1f %s' % (count / size, unit)
    return '%d bytes' % count


# ---- host file handling --------------------------------------------------------------------------------------------
def allocated(path):
    """Bytes the image really occupies on the host (a sparse file costs only what was written)."""
    if os.name == 'nt':
        import ctypes
        from ctypes import wintypes
        kernel = ctypes.WinDLL('kernel32', use_last_error=True)
        kernel.GetCompressedFileSizeW.restype = wintypes.DWORD
        kernel.GetCompressedFileSizeW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(wintypes.DWORD)]
        high = wintypes.DWORD(0); low = kernel.GetCompressedFileSizeW(str(path), ctypes.byref(high))
        if low == 0xFFFFFFFF and ctypes.get_last_error(): return os.path.getsize(path)
        return (high.value << 32) + low
    return os.stat(path).st_blocks * 512


def create_sparse(path, size):
    """A new file of `size` zero bytes that occupies nothing. Not with truncate(): on Windows the C runtime extends a
    file by writing zeros, which makes a 64 GiB image cost 64 GiB (and minutes)."""
    if os.name != 'nt':
        with open(path, 'xb') as f: f.truncate(size)
        return
    import ctypes
    from ctypes import wintypes
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.CreateFileW.restype = wintypes.HANDLE
    kernel.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    kernel.DeviceIoControl.argtypes = [wintypes.HANDLE, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD,
                                       ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p]
    kernel.SetFilePointerEx.argtypes = [wintypes.HANDLE, ctypes.c_longlong, ctypes.c_void_p, wintypes.DWORD]
    kernel.SetEndOfFile.argtypes = [wintypes.HANDLE]; kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    handle = kernel.CreateFileW(str(path), 0xC0000000, 0, None, 1, 0x80, None)          # CREATE_NEW
    if handle == wintypes.HANDLE(-1).value: raise ctypes.WinError(ctypes.get_last_error())
    try:
        done = wintypes.DWORD(0)
        if not kernel.DeviceIoControl(handle, 0x900C4, None, 0, None, 0, ctypes.byref(done), None):   # FSCTL_SET_SPARSE
            raise OSError('this drive cannot hold sparse files (NTFS is needed): ' + str(ctypes.WinError(ctypes.get_last_error())))
        if not kernel.SetFilePointerEx(handle, size, None, 0) or not kernel.SetEndOfFile(handle):
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        kernel.CloseHandle(handle)


def extend_sparse(path, size):
    """Grow an existing sparse file to `size` without writing the new range."""
    if os.name != 'nt':
        with open(path, 'r+b') as f: f.truncate(size)
        return
    with open(path, 'r+b') as f:
        f.seek(size - 1); f.write(b'\0')      # one byte: NTFS leaves the gap of a sparse file unallocated


def in_use(path):
    """True while another program (a running VM) has the image open. Windows: QEMU opens it without write sharing."""
    if os.name != 'nt':
        try:
            import fcntl
            with open(path, 'r+b') as f:
                try: fcntl.lockf(f, fcntl.LOCK_EX | fcntl.LOCK_NB); fcntl.lockf(f, fcntl.LOCK_UN)
                except OSError: return True
        except (ImportError, OSError):
            return False
        return False
    import ctypes
    from ctypes import wintypes
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.CreateFileW.restype = wintypes.HANDLE
    kernel.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    handle = kernel.CreateFileW(str(path), 0x80000000, 0, None, 3, 0x80, None)          # read access, share with nobody
    if handle == wintypes.HANDLE(-1).value:
        return ctypes.get_last_error() in (32, 33)                                    # sharing / lock violation
    kernel.CloseHandle(handle)
    return False


def read_only(path):
    return not os.access(path, os.W_OK) or not (os.stat(path).st_mode & stat.S_IWRITE)


# ---- GPT -----------------------------------------------------------------------------------------------------------
def _gpt_header(my, alternate, first_usable, last_usable, disk_guid, entries_lba, entries_crc):
    header = bytearray(struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x00010000, 92, 0, 0, my, alternate, first_usable, last_usable,
                                   disk_guid.bytes_le, entries_lba, ENTRIES, ENTRY_SIZE, entries_crc))
    struct.pack_into('<I', header, 16, zlib.crc32(bytes(header[:92])) & 0xFFFFFFFF)
    return bytes(header).ljust(SECTOR, b'\0')


def write_gpt(path, total_sectors, first, last, disk_guid, part_guid):
    table_sectors = ENTRIES * ENTRY_SIZE // SECTOR
    name = LABEL.encode('utf-16-le')
    table = (LINUX_HOME.bytes_le + part_guid.bytes_le + struct.pack('<QQQ', first, last, 0) + name.ljust(72, b'\0')).ljust(ENTRIES * ENTRY_SIZE, b'\0')
    crc = zlib.crc32(table) & 0xFFFFFFFF
    mbr = bytearray(SECTOR)
    struct.pack_into('<B3sB3sII', mbr, 446, 0, b'\x00\x02\x00', 0xEE, b'\xff\xff\xff', 1, min(total_sectors - 1, 0xFFFFFFFF))
    mbr[510:512] = b'\x55\xaa'
    first_usable, last_usable = 2 + table_sectors, total_sectors - 2 - table_sectors
    with open(path, 'r+b') as f:
        f.seek(0); f.write(mbr); f.write(_gpt_header(1, total_sectors - 1, first_usable, last_usable, disk_guid, 2, crc)); f.write(table)
        f.seek((total_sectors - 1 - table_sectors) * SECTOR); f.write(table)
        f.write(_gpt_header(total_sectors - 1, 1, first_usable, last_usable, disk_guid, total_sectors - 1 - table_sectors, crc))


def volume(path):
    """(byte offset, byte length) of the games volume in the image; ValueError when it is not a games disk."""
    size = os.path.getsize(path)
    if size < 2 * MIB: raise ValueError('too small to be a games disk')
    with open(path, 'rb') as f:
        head = f.read(34 * SECTOR)
        if head[510:512] != b'\x55\xaa' or head[446 + 4] != 0xEE or head[512:520] != b'EFI PART':
            raise ValueError('no GPT: not a games disk made by "games-disk create"')
        header_size, = struct.unpack_from('<I', head, 512 + 12); stored, = struct.unpack_from('<I', head, 512 + 16)
        header = bytearray(head[512:512 + header_size]); header[16:20] = bytes(4)
        if not 92 <= header_size <= SECTOR or zlib.crc32(bytes(header)) & 0xFFFFFFFF != stored: raise ValueError('damaged GPT header')
        table_lba, count, entry_size, table_crc = struct.unpack_from('<QIII', head, 512 + 72)
        if entry_size != ENTRY_SIZE or count > 4096: raise ValueError('unsupported GPT entry array')
        f.seek(table_lba * SECTOR); table = f.read(count * entry_size)
        if zlib.crc32(table) & 0xFFFFFFFF != table_crc: raise ValueError('damaged GPT entry array')
        for i in range(count):
            entry = table[i * entry_size:(i + 1) * entry_size]
            if entry[:16] != LINUX_HOME.bytes_le: continue
            first, last = struct.unpack_from('<QQ', entry, 32)
            if first < 34 or last < first or (last + 1) * SECTOR > size: raise ValueError('GPT partition outside the image')
            return first * SECTOR, (last - first + 1) * SECTOR
    raise ValueError('no games partition in the GPT')


# ---- the volume ----------------------------------------------------------------------------------------------------
def needs_recovery(lib, path, base, length):
    fs = lib.Ext4(str(path), base=base, length=length)
    try:
        if not fs.sb.incompat & lib.INCOMPAT_RECOVER: return False
        journal = lib.journal_super(fs)
        return bool(journal and journal['start'])
    finally:
        fs.f.close()


def replay_journal(lib, path, base, length):
    """Apply the committed transactions of the journal to the image (what the kernel does at mount)."""
    fs = lib.Ext4(str(path), writable=True, base=base, length=length)
    try:
        blocks = lib.journal_replay(fs, apply_to_overlay=False)
        sb = lib.Super(fs._read_raw(1024, 1024))              # the replay may have rewritten the superblock
        sb.incompat = sb.incompat & ~lib.INCOMPAT_RECOVER
        sb.checksum = fs.sb_csum(sb.raw)
        fs.f.seek(fs.base + 1024); fs.f.write(sb.raw); fs.f.flush(); os.fsync(fs.f.fileno())
    finally:
        fs.f.close()
    return blocks


class Disk:
    """The games image opened for one command. `write=True` refuses a running VM and a read-only file, and replays a
    journal that needs it first."""
    def __init__(self, path, write=False):
        self.path = Path(path); self.lib = ext4lib()
        if not self.path.is_file():
            raise SystemExit('no games disk at %s\nmake one with:  python -I arch/x86_64/build.py games-disk create --size 64G' % self.path)
        if in_use(self.path):
            raise SystemExit('the games disk is in use (NexusOS is running?): shut NexusOS down first, then run this again')
        try: self.base, self.length = volume(self.path)
        except (ValueError, OSError, struct.error) as error: raise SystemExit('%s: %s' % (self.path, error))
        self.replayed = 0
        try:
            recovery = needs_recovery(self.lib, self.path, self.base, self.length)
        except (ValueError, OSError, struct.error, IndexError, KeyError) as error:
            raise SystemExit('%s: the ext4 volume is damaged (%s); run "games-disk check"' % (self.path, error))
        if write:
            if read_only(self.path): raise SystemExit('%s is read-only on this PC: clear the attribute first' % self.path)
            if recovery:
                print('[games] NexusOS was not shut down cleanly: replaying the journal first', flush=True)
                self.replayed = replay_journal(self.lib, self.path, self.base, self.length)
            self.fs = self.lib.Writer(str(self.path), base=self.base, length=self.length)
        else:
            overlay = None
            if recovery:                                       # read the volume as it will be after the replay
                probe = self.lib.Ext4(str(self.path), base=self.base, length=self.length)
                self.replayed = self.lib.journal_replay(probe, apply_to_overlay=True); overlay = probe.overlay; probe.f.close()
            self.fs = self.lib.Ext4(str(self.path), overlay=overlay, base=self.base, length=self.length)
        self.write = write

    def close(self):
        if self.write: self.fs.close()
        else: self.fs.f.close()

    def __enter__(self): return self

    def __exit__(self, kind, value, trace):
        self.close(); return False

    def free_bytes(self):
        return self.fs.sb.free_blocks * BLOCK


def guest_parts(name):
    """Path components of a name given on the command line; nothing may leave the disk."""
    parts = [p for p in name.replace('\\', '/').split('/') if p and p != '.']
    if not parts or any(p == '..' or len(p.encode('utf-8')) > 255 or '\0' in p for p in parts): raise SystemExit('bad name: ' + name)
    return parts


def tree_size(lib, fs, ino):
    """(bytes, files) below a directory or of one file."""
    inode = fs.read_inode(ino)
    if (inode.mode & lib.S_IFMT) != lib.S_IFDIR: return inode.size, 1
    total = files = 0
    for _, _, child in lib.walk(fs, ino):
        if (child.mode & lib.S_IFMT) != lib.S_IFDIR: total += child.size; files += 1
    return total, files


def host_tree(path):
    """(bytes, files, directories) of a host file or folder; links are not followed."""
    if not os.path.isdir(path): return os.path.getsize(path), 1, 0
    total = files = dirs = 0
    for base, names, leaves in os.walk(path):
        dirs += 1
        names[:] = [n for n in names if not os.path.islink(os.path.join(base, n))]
        for leaf in leaves:
            full = os.path.join(base, leaf)
            if os.path.islink(full) or not os.path.isfile(full): continue
            total += os.path.getsize(full); files += 1
    return total, files, dirs


def file_mode(lib, path):
    """0755 for Linux programs and scripts, else 0644 (Windows programs need no execute bit under Wine)."""
    try:
        with open(path, 'rb') as f: head = f.read(4)
    except OSError:
        return 0o644
    return 0o755 if head[:2] == b'#!' or head == b'\x7fELF' else 0o644


class Progress:
    def __init__(self, total):
        self.total, self.done, self.last, self.start = max(total, 1), 0, 0.0, time.time()

    def add(self, count):
        self.done += count
        now = time.time()
        if now - self.last >= 2 and self.total > 64 * MIB:
            self.last = now
            rate = self.done / max(now - self.start, 0.001)
            print('[games]   %3d%%  %s of %s  (%s/s)' % (self.done * 100 // self.total, human(self.done), human(self.total), human(int(rate))), flush=True)


def put_file(disk, host, parent, progress):
    lib, fs = disk.lib, disk.fs
    info = os.stat(host)

    def chunks():
        with open(host, 'rb') as source:
            while block := source.read(8 * MIB):
                progress.add(len(block)); yield block
    return fs.make_file(chunks(), info.st_size, file_mode(lib, host), DESKTOP_UID, DESKTOP_GID, info.st_mtime_ns, parent)


def put_tree(disk, host, parent, progress):
    """Copy a host folder below directory inode `parent`; every directory is written once, with all its entries."""
    fs = disk.fs
    info = os.stat(host)
    ino, inode = fs.begin_dir(parent, 0o755, DESKTOP_UID, DESKTOP_GID, info.st_mtime_ns)
    entries = []
    with os.scandir(host) as listing:
        children = sorted(listing, key=lambda e: e.name)
    for child in children:
        name = child.name.encode('utf-8', 'surrogateescape')
        if len(name) > 255: raise SystemExit('name too long for the games disk: ' + child.path)
        if child.is_symlink(): continue                         # a link on this PC means nothing inside NexusOS
        if child.is_dir(): entries.append((name, put_tree(disk, child.path, ino, progress), 2))
        elif child.is_file(): entries.append((name, put_file(disk, child.path, ino, progress), 1))
    fs.finish_dir(ino, inode, parent, entries)
    return ino


def link_directory(fs, parent, name, ino):
    """Enter a finished directory inode in `parent` (what mkdir_in does after building an empty one)."""
    fs.add_entry(parent, name, ino, 2)
    pinode = fs.read_inode(parent)
    if pinode.links < 65000: pinode.links += 1
    fs.write_inode(parent, pinode)


def drop_inode(lib, fs, ino):
    """Free an inode and everything below it. Its own entry is the caller's business; the entries of a directory
    that goes away as a whole are not removed one by one (each removal would rewrite the directory)."""
    inode = fs.read_inode(ino)
    if (inode.mode & lib.S_IFMT) == lib.S_IFDIR:
        for entry, child, _ in fs.dir_entries(ino, inode):
            if entry not in (b'.', b'..'): drop_inode(lib, fs, child)
        inode = fs.read_inode(ino); inode.links = 2; fs.write_inode(ino, inode)   # its subdirectories are gone
    fs.unlink_inode(ino)


def remove_tree(lib, fs, parent, name):
    """Remove the entry `name` of directory `parent` with everything below it."""
    entry = next((e for e in fs.dir_entries(parent) if e[0] == name), None)
    if not entry: raise FileNotFoundError(name.decode('utf-8', 'replace'))
    _, ino, kind = entry
    fs.remove_entry(parent, name)
    if kind == 2:
        pinode = fs.read_inode(parent)
        if pinode.links > 2: pinode.links -= 1
        fs.write_inode(parent, pinode)
    drop_inode(lib, fs, ino)


# ---- commands ------------------------------------------------------------------------------------------------------
def create(path, size, quiet=False):
    path = Path(path)
    if path.exists(): raise SystemExit('%s exists already; a games disk is never overwritten (delete the file yourself to start over)' % path)
    path.parent.mkdir(parents=True, exist_ok=True)
    lib = ext4lib()
    total = size // SECTOR
    first, last = FIRST_LBA, total - FIRST_LBA - 1
    base, length = first * SECTOR, (last - first + 1) * SECTOR
    made = False
    try:
        create_sparse(path, base + length); made = True         # mkfs formats from `base` to the end of the file
        # the journal is one run inside the first block group (mkfs) and at most the 64 MiB the system's own ext4
        # volumes use: the size the kernel driver is tested with
        journal = min(lib.default_journal_blocks(length // BLOCK), 16384)
        lib.mkfs(str(path), None, base=base, label=LABEL.encode(), inode_ratio=INODE_RATIO, journal_blocks=journal)
        fs = lib.Writer(str(path), base=base, length=length)
        fs.setattr('/', mode=0o755, uid=DESKTOP_UID, gid=DESKTOP_GID)
        fs.ensure_dir([INCOMING], 0o755, DESKTOP_UID, DESKTOP_GID)
        fs.close()
        extend_sparse(path, size)
        write_gpt(path, total, first, last, uuid.uuid4(), uuid.uuid4())
        checker = lib.Checker(str(path), base=base)
        errors = checker.run(); checker.fs.f.close()
        if errors: raise SystemExit('self-check of the new games disk failed: ' + '; '.join(errors[:5]))
    except BaseException as error:
        import gc, traceback
        traceback.clear_frames(error.__traceback__); gc.collect()   # a half-made volume object still holds the file open
        try:
            if made: path.unlink()                               # never a file another program made meanwhile
        except OSError: pass
        raise
    if not quiet:
        print('[games] made %s: %s for games, occupying %s on this PC now (it grows as games are stored)' % (path, human(length), human(allocated(path))))
        print('[games] it is attached at the next start of NexusOS (build.py desktop) and appears as /games')
    return path


def info(path):
    with Disk(path) as disk:
        sb = disk.fs.sb
        total, free = sb.blocks_count * BLOCK, disk.free_bytes()
        state = 'clean' if sb.state & disk.lib.STATE_VALID and not disk.replayed else 'not shut down cleanly (journal replayed at the next start)' if disk.replayed else 'in use or interrupted edit'
        if sb.state & disk.lib.STATE_ERROR: state = 'ERRORS recorded: run "games-disk check"'
        print('games disk   %s' % disk.path)
        print('size         %s (%s used, %s free)' % (human(total), human(total - free), human(free)))
        print('on this PC   %s%s' % (human(allocated(disk.path)), ', read-only file' if read_only(disk.path) else ''))
        print('files        %d' % (sb.inodes_count - sb.free_inodes - 10))
        print('state        %s' % state)
        print('label, UUID  %s, %s' % (sb.volume_name.rstrip(b'\0').decode('ascii', 'replace'), uuid.UUID(bytes=bytes(sb.uuid))))
    return 0


def check(path):
    path = Path(path)
    if not path.is_file(): raise SystemExit('no games disk at %s' % path)
    if in_use(path): raise SystemExit('the games disk is in use (NexusOS is running?): shut NexusOS down first')
    try: base, _ = volume(path)
    except (ValueError, OSError, struct.error) as error: print('[games] %s: %s' % (path, error)); return 1
    lib = ext4lib()
    try:
        checker = lib.Checker(str(path), base=base); errors = checker.run()
    except Exception as error:   # noqa: BLE001 - any parse failure of a damaged volume is the answer
        print('[games] %s: the ext4 volume cannot be read: %s' % (path, error)); return 1
    for line in errors[:100]: print('ERROR:', line)
    stats = getattr(checker, 'stats', {})
    print('[games] %s: %s; %d files and folders, %s free%s' % (path, 'CLEAN' if not errors else '%d ERRORS' % len(errors), stats.get('inodes', 0),
                                                               human(stats.get('free_blocks', 0) * BLOCK),
                                                               ', journal to replay (%d blocks)' % checker.replayed if checker.replayed else ''))
    return 1 if errors else 0


def add(path, sources, name=None, replace=False):
    if name and len(sources) != 1: raise SystemExit('--as needs exactly one PATH')
    sources = [os.path.abspath(s) for s in sources]
    for source in sources:
        if not os.path.exists(source): raise SystemExit('not found on this PC: ' + source)
    if Path(path).is_file() and any(os.path.samefile(s, path) for s in sources): raise SystemExit('that is the games disk itself')
    with Disk(path, write=True) as disk:
        lib, fs = disk.lib, disk.fs
        incoming = fs.ensure_dir([INCOMING], 0o755, DESKTOP_UID, DESKTOP_GID)
        for source in sources:
            leaf = guest_parts(name or os.path.basename(source.rstrip('\\/')))
            if len(leaf) != 1: raise SystemExit('--as takes one name, not a path')
            target = leaf[0].encode('utf-8')
            total, files, dirs = host_tree(source)
            existing = next((e for e in fs.dir_entries(incoming) if e[0] == target), None)
            reclaim = 0
            if existing:
                if not replace: raise SystemExit('/games/%s/%s exists already (use --replace, or --as NAME)' % (INCOMING, leaf[0]))
                reclaim = tree_size(lib, fs, existing[1])[0]
            # data blocks + one inode block share per file + directory blocks, with a small reserve
            wanted = total + (files + dirs) * BLOCK + 16 * MIB
            if wanted > disk.free_bytes() + reclaim:
                raise SystemExit('not enough room on the games disk: %s needed, %s free' % (human(wanted), human(disk.free_bytes() + reclaim)))
            if existing: remove_tree(lib, fs, incoming, target)
            started = time.time(); progress = Progress(total)
            print('[games] adding %s (%s%s)' % (source, human(total), ', %d files' % files if dirs else ''), flush=True)
            try:
                if os.path.isdir(source): link_directory(fs, incoming, target, put_tree(disk, source, incoming, progress))
                else: fs.add_entry(incoming, target, put_file(disk, source, incoming, progress), 1)
            except OSError as error:
                if getattr(error, 'errno', None) == 28: raise SystemExit('the games disk is full; run "games-disk check" and remove something')
                raise
            seconds = max(time.time() - started, 0.001)
            print('[games] /games/%s/%s  %s in %.0f s (%s/s)' % (INCOMING, leaf[0], human(total), seconds, human(int(total / seconds))), flush=True)
        print('[games] %s free on the games disk; start NexusOS and open Files > Games > %s' % (human(disk.free_bytes()), INCOMING))
    return 0


def listing(path, folder=INCOMING):
    with Disk(path) as disk:
        lib, fs = disk.lib, disk.fs
        parts = [p for p in folder.replace('\\', '/').split('/') if p and p != '.']
        if parts[:1] == ['games']: parts = parts[1:]             # "/games/incoming" as the user sees it
        if any(p == '..' for p in parts): raise SystemExit('bad folder')
        ino = fs.lookup('/'.join(parts))
        if not ino: raise SystemExit('no such folder on the games disk: /games/' + '/'.join(parts))
        inode = fs.read_inode(ino)
        if (inode.mode & lib.S_IFMT) != lib.S_IFDIR: raise SystemExit('not a folder: /games/' + '/'.join(parts))
        rows = []
        for entry, child, kind in fs.dir_entries(ino, inode):
            if entry in (b'.', b'..'): continue
            size, files = tree_size(lib, fs, child)
            when = time.strftime('%Y-%m-%d %H:%M', time.localtime(fs.read_inode(child).get_time('mtime') // 10**9))
            rows.append((entry.decode('utf-8', 'replace') + ('/' if kind == 2 else ''), size, files if kind == 2 else None, when))
        print('/games/%s on %s' % ('/'.join(parts), disk.path))
        for label, size, files, when in sorted(rows, key=lambda r: r[0].lower()):
            print('  %-44s %10s  %s%s' % (label, human(size), when, '  (%d files)' % files if files is not None else ''))
        if not rows: print('  (empty)')
        print('%s free of %s' % (human(disk.free_bytes()), human(fs.sb.blocks_count * BLOCK)))
    return 0


def remove(path, names):
    with Disk(path, write=True) as disk:
        lib, fs = disk.lib, disk.fs
        incoming = fs.lookup(INCOMING)
        if not incoming: raise SystemExit('/games/%s does not exist' % INCOMING)
        for name in names:
            parts = guest_parts(name)
            if parts[:2] == ['games', INCOMING]: parts = parts[2:]
            elif parts[:1] == [INCOMING]: parts = parts[1:]
            if not parts: raise SystemExit('name what to remove from /games/%s' % INCOMING)
            parent = incoming
            for part in parts[:-1]:
                hit = next((e for e in fs.dir_entries(parent) if e[0] == part.encode('utf-8') and e[2] == 2), None)
                if not hit: raise SystemExit('not on the games disk: /games/%s/%s' % (INCOMING, '/'.join(parts)))
                parent = hit[1]
            try: remove_tree(lib, fs, parent, parts[-1].encode('utf-8'))
            except FileNotFoundError: raise SystemExit('not on the games disk: /games/%s/%s' % (INCOMING, '/'.join(parts)))
            print('[games] removed /games/%s/%s' % (INCOMING, '/'.join(parts)))
        print('[games] %s free on the games disk' % human(disk.free_bytes()))
    return 0


def get(path, name, destination):
    """Copy a file or folder of the games disk (a path below /games) to a host folder."""
    with Disk(path) as disk:
        lib, fs = disk.lib, disk.fs
        parts = guest_parts(name)
        if parts[:1] == ['games']: parts = parts[1:]
        ino = fs.lookup('/'.join(parts))
        if not ino: raise SystemExit('not on the games disk: /games/' + '/'.join(parts))
        destination = Path(destination); destination.mkdir(parents=True, exist_ok=True)

        def copy_file(inode, target):
            if target.exists(): raise SystemExit('exists on this PC already: %s' % target)
            with open(target, 'wb') as out:
                for logical, physical, count, uninit in sorted(fs.file_blocks(inode)):
                    if uninit: continue                          # preallocated, never written: reads as zeros
                    for at in range(0, count, 2048):
                        run = min(2048, count - at); offset = (logical + at) * BLOCK
                        if offset >= inode.size: break
                        out.seek(offset); out.write(fs.read_run(physical + at, run)[:inode.size - offset])
                out.truncate(inode.size)                         # holes and the tail (a short file only grows here)

        def copy(ino, target):
            inode = fs.read_inode(ino); kind = inode.mode & lib.S_IFMT
            if kind == lib.S_IFDIR:
                target.mkdir(exist_ok=False)
                for entry, child, _ in fs.dir_entries(ino, inode):
                    if entry in (b'.', b'..'): continue
                    name = entry.decode('utf-8', 'replace')
                    # a name on the volume is the guest's choice (ext4 allows \ and :): it must stay one path component here
                    if name in ('', '.', '..') or any(ch in name for ch in '/\\:') or any(ord(ch) < 32 for ch in name) or (target / name).resolve().parent != target.resolve():
                        print('[games] skipped /games/%s: its name cannot be a file name on this PC' % '/'.join([*parts, name])); continue
                    copy(child, target / name)
            elif kind == lib.S_IFREG: copy_file(inode, target)
        copy(ino, destination / parts[-1])
        print('[games] copied /games/%s to %s' % ('/'.join(parts), destination / parts[-1]))
    return 0


# ---- launcher (build.py desktop / chrome) --------------------------------------------------------------------------
def launcher_options(legacy=False, path=None, say=print):
    """QEMU options that attach the games disk, or [] (with one line saying why) when there is none to attach.
    Nothing here may stop the system from starting: a missing, empty, foreign, locked or read-only file is handled."""
    path = Path(path) if path else default_path()
    try:
        if not path.is_file():
            say('[games] no games disk (%s): Windows games are stored on the small system disk. Make one with: build.py games-disk create' % path)
            return []
        if os.path.getsize(path) < 2 * MIB:
            say('[games] %s is empty or too small: not attached (delete it and run: build.py games-disk create)' % path); return []
        if in_use(path):
            say('[games] %s is open in another program: not attached in this session' % path); return []
        try: volume(path)
        except (ValueError, OSError, struct.error) as error:
            say('[games] %s is not a games disk (%s): not attached' % (path, error)); return []
        # A file this PC does not let us write (read-only attribute, permissions, read-only media) is not attached:
        # Windows programs cannot run from a prefix they cannot write, and the VM would not start with a writable
        # drive on it. The message says what to do.
        try:
            if read_only(path): raise PermissionError('read-only attribute')
            with open(path, 'r+b'): pass
        except OSError as error:
            say('[games] %s cannot be written on this PC (%s): not attached. Clear the read-only attribute to use it' % (path, error)); return []
        name = str(path).replace(',', ',,')                       # QEMU's option syntax: a comma in a value is doubled
        if legacy: return ['-drive', 'format=raw,if=ide,index=1,file=%s' % name]
        return ['-drive', 'if=none,id=games,format=raw,file=%s' % name, '-device', 'nvme,serial=nexus-games,drive=games']
    except OSError as error:
        say('[games] %s cannot be used (%s): not attached' % (path, error)); return []


def main(argv):
    parser = argparse.ArgumentParser(prog='games_disk.py', description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--disk', type=Path, help='the image file (default: the NEXUS_GAMES_DISK setting, else out/games64.img)')
    commands = parser.add_subparsers(dest='command', required=True)
    p = commands.add_parser('create'); p.add_argument('--size', default='64G')
    commands.add_parser('info'); commands.add_parser('check'); commands.add_parser('path')
    p = commands.add_parser('add'); p.add_argument('paths', nargs='+'); p.add_argument('--as', dest='name'); p.add_argument('--replace', action='store_true')
    p = commands.add_parser('list'); p.add_argument('folder', nargs='?', default=INCOMING)
    p = commands.add_parser('remove'); p.add_argument('names', nargs='+')
    p = commands.add_parser('get'); p.add_argument('name'); p.add_argument('destination')
    options = parser.parse_args(argv)
    path = options.disk or default_path()
    if nexus_user_disk(path): raise SystemExit('refusing %s: that is the system disk' % path)
    if options.command == 'create': create(path, parse_size(options.size)); return 0
    if options.command == 'path': print(path); return 0
    if options.command == 'info': return info(path)
    if options.command == 'check': return check(path)
    if options.command == 'add': return add(path, options.paths, options.name, options.replace)
    if options.command == 'list': return listing(path, options.folder)
    if options.command == 'remove': return remove(path, options.names)
    if options.command == 'get': return get(path, options.name, options.destination)
    return 2


def nexus_user_disk(path):
    try: return _module('nexus_games_paths_check', HERE / 'nexus_paths.py').is_user_disk(path)
    except Exception: return False   # noqa: BLE001


def build_py(argv):
    """`build.py games-disk ...` and `build.py games ...` (argv = everything after build.py)."""
    if argv[0] == 'games-disk':
        if len(argv) < 2 or argv[1] not in ('create', 'info', 'check', 'path'):
            raise SystemExit('usage: build.py games-disk create [--size 64G] | info | check | path')
        return main(argv[1:])
    if len(argv) < 2 or argv[1] not in ('add', 'list', 'remove', 'get'):
        raise SystemExit('usage: build.py games add PATH... [--as NAME] [--replace] | list [FOLDER] | remove NAME... | get NAME HOST_FOLDER')
    return main(argv[1:])


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
