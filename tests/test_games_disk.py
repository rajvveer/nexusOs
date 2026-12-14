"""The games disk: a sparse ext4 image beside the system disk (arch/x86_64/games_disk.py, ext4_mount.c, gameplay_install.py).

    python -I tests/test_games_disk.py WORK [--disk PREPARED_DESKTOP.img] [--cases host,kernel,desk,broken]
           [--big-gib 5] [--size 64G] [--accel auto|whpx|tcg] [--qmp-port 4970] [--http-port 9370]

  host    no VM: create (really sparse, never overwrites, size limits), add / list / get / remove / --replace / --as,
          a folder with nested, long and non-ASCII names, not enough room is refused before anything is written,
          refusal while another program holds the image, what the launcher does with a missing, empty, foreign and
          read-only file, `build.py games-disk|games ...` as the user types it, gameplay_install.py on a FAT image
          (install twice, an fstab that had a line before, uninstall).
  kernel  an ext4 ROOT (out/apps64-ext4.img) with the helper arch/x86_64/gamedisk_user.c as /sbin/init (uid 0) and
          the games volume, a second games-type volume, a FAT disk and damaged volumes attached: /etc/fstab mounted
          the games volume beside the ext4 root (two driver instances), POSIX behaviour, EBUSY for a second volume,
          unmount / other volume / mount again, a full volume (ENOSPC, room back after delete), wrong type and
          options, every damaged volume refused or failing cleanly, read-only mount and remounts, clean power-off.
          The host then checks both images (clean, the data the guest wrote).
  desk    the desktop disk (--disk, booted through an overlay; a 64 GiB games image by default): boot 1 = the fstab
          line mounts it at /games for the desktop user, files added on the host have the same SHA-256 in the guest,
          POSIX behaviour as uid 1000, a file of --big-gib GiB, then "a game saving" in a loop while the host cuts
          the power; the host checks the image (journal to replay, clean after it, the big file bit for bit);
          boot 2 = the kernel replays the journal, every save reported before the cut is there and whole, the big
          file verifies, the volume is writable, shut down through Aurora's power dialog; the host finds the image
          clean, reads a file the guest wrote and removes one; boot 3 = the guest sees the removal.
  broken  the desktop disk with a damaged volume in place of the games disk: the system starts, /games stays the
          empty folder of the system disk, and the same boot with no games disk at all.
Result: WORK/result.json; logs WORK/<case>*.log. Images are deleted at the end (--keep keeps them).
"""
from pathlib import Path
import argparse
import hashlib
import json
import os
import random
import re
import shutil
import stat
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import aurora_vm  # noqa: E402
import wine_host  # noqa: E402
import wine_io_vm  # noqa: E402

ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path)
ap.add_argument('--disk', type=Path, help='a desktop disk (never written: booted through an overlay); needed for desk and broken')
ap.add_argument('--cases', default='host,kernel,desk,broken')
ap.add_argument('--big-gib', type=float, default=5.0)
ap.add_argument('--size', default='64G', help='size of the games image of the desk case')
ap.add_argument('--accel', default='auto', choices=('auto', 'whpx', 'tcg'))
ap.add_argument('--qmp-port', type=int, default=4970); ap.add_argument('--http-port', type=int, default=9370)
ap.add_argument('--keep', action='store_true')
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
CASES = [c for c in args.cases.split(',') if c]
OUT = aurora_vm.OUT
ZIG = ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'
PYTHON = [sys.executable, '-I']
games = aurora_vm.module('test_games_disk_module', ROOT / 'arch/x86_64/games_disk.py')
gameplay = aurora_vm.module('test_gameplay_install', ROOT / 'arch/x86_64/gameplay_install.py')
ext4lib = games.ext4lib()
fatput = aurora_vm.module('test_games_fatput', ROOT / 'userland/fatput.py')
nexus_paths = aurora_vm.module('test_games_nexus_paths', ROOT / 'arch/x86_64/nexus_paths.py')
if args.disk: nexus_paths.refuse_user_disk(args.disk, '--disk')
ACCEL = ('whpx' if aurora_vm.whpx_usable() else 'tcg') if args.accel == 'auto' else args.accel
checks = []; made = []
result = {'test': 'games_disk', 'passed': False, 'cases': CASES, 'checks': checks, 'numbers': {}}
started = time.time()


def check(case, name, ok, detail=''):
    checks.append({'case': case, 'check': name, 'ok': bool(ok), 'detail': str(detail)[:1200]})
    print('%s %-7s %s%s' % ('PASS' if ok else 'FAIL', case, name, '' if ok else '  (%s)' % str(detail)[:500]), flush=True)
    return bool(ok)


def tool(*argv, image=None, expect=0):
    """`python -I arch/x86_64/build.py games|games-disk ...` as the user runs it; NEXUS_GAMES_DISK names the image."""
    env = dict(os.environ)
    if image: env['NEXUS_GAMES_DISK'] = str(image)
    done = subprocess.run([*PYTHON, str(ROOT / 'arch/x86_64/build.py'), *map(str, argv)], capture_output=True, text=True, env=env, cwd=ROOT)
    text = done.stdout + done.stderr
    return done.returncode == expect if expect is not None else True, done.returncode, text


def new_image(name, size='1G', label=None):
    path = WORK / name; path.unlink(missing_ok=True); made.append(path)
    games.create(path, games.parse_size(size), quiet=True)
    if label:
        base, length = games.volume(path); fs = ext4lib.Writer(str(path), base=base, length=length)
        fs.sb.volume_name = label.encode()[:16].ljust(16, b'\0'); fs.close()
    return path


def part_uuid(path):
    """/dev/disk/by-partuuid name of the image's partition (lower-case GUID text)."""
    import uuid
    with open(path, 'rb') as f: f.seek(2 * 512 + 16); raw = f.read(16)
    return str(uuid.UUID(bytes_le=raw))


def sha(path):
    with open(path, 'rb') as f: return hashlib.file_digest(f, 'sha256').hexdigest()


def tree_hashes(root):
    return {str(p.relative_to(root)).replace('\\', '/'): sha(p) for p in sorted(Path(root).rglob('*')) if p.is_file()}


def make_tree(root, seed=1, files=40):
    """A folder as a game ships it: nested, names with blanks and non-ASCII letters, an empty file, an empty folder."""
    rng = random.Random(seed); root = Path(root)
    if root.exists(): shutil.rmtree(root)
    (root / 'Data' / 'Levels' / 'World 1').mkdir(parents=True); (root / 'empty folder').mkdir(); (root / 'Sauvegardes été').mkdir()
    (root / 'Setup.exe').write_bytes(b'MZ' + rng.randbytes(300000)); (root / 'readme.txt').write_bytes(b'NexusOS games disk test\r\n')
    (root / 'Data' / 'empty.dat').write_bytes(b''); (root / 'Sauvegardes été' / 'héros.sav').write_bytes(rng.randbytes(5000))
    (root / ('L' + 'o' * 120 + 'ng name.bin')).write_bytes(rng.randbytes(1234))
    for i in range(files): (root / 'Data' / 'Levels' / 'World 1' / ('level %03d.pak' % i)).write_bytes(rng.randbytes(rng.randrange(1, 200000)))
    return root


def stream_words(first_word, count, seed):
    """gamedisk_user.c stream(): splitmix64 finalizer of (word index + seed term), as little-endian bytes."""
    import numpy as np
    with np.errstate(over='ignore'):
        x = np.arange(first_word, first_word + count, dtype=np.uint64) + np.uint64((seed * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF)
        x = x + np.uint64(0x9E3779B97F4A7C15)
        x = (x ^ (x >> np.uint64(30))) * np.uint64(0xBF58476D1CE4E5B9)
        x = (x ^ (x >> np.uint64(27))) * np.uint64(0x94D049BB133111EB)
        x = x ^ (x >> np.uint64(31))
    return x.astype('<u8').tobytes()


def verify_on_host(image, guest, size, seed):
    """Read a file of the image with the host tools and compare it with the helper's stream. (ok, detail)"""
    with games.Disk(image) as disk:
        fs = disk.fs; ino = fs.lookup(guest)
        if not ino: return False, 'not on the image: ' + guest
        inode = fs.read_inode(ino)
        if inode.size != size: return False, 'size %d, expected %d' % (inode.size, size)
        covered = 0
        for logical, physical, count, uninit in sorted(fs.file_blocks(inode)):
            if logical * 4096 != covered: return False, 'hole at byte %d' % covered
            for at in range(0, count, 2048):
                run = min(2048, count - at); offset = (logical + at) * 4096
                if offset >= size: break
                data = fs.read_run(physical + at, run)[:size - offset]
                if uninit or data != stream_words(offset // 8, (len(data) + 7) // 8, seed)[:len(data)]: return False, 'difference in the 8 MiB at byte %d' % offset
            covered = (logical + count) * 4096
        return covered >= size, 'covered %d of %d' % (covered, size)


def image_state(image):
    """(errors, journal blocks to replay, cleanly unmounted) from the checker."""
    base, _ = games.volume(image)
    checker = ext4lib.Checker(str(image), base=base); errors = checker.run()
    sb = checker.fs.sb; clean = bool(sb.state & ext4lib.STATE_VALID) and not (sb.incompat & ext4lib.INCOMPAT_RECOVER) and not checker.replayed
    checker.fs.f.close()
    return errors, checker.replayed, clean


def build_helper():
    elf = WORK / 'gamedisk.elf'
    subprocess.run([str(ZIG), 'cc', '-target', 'x86_64-linux-gnu.2.36', '-O2', '-fPIE', '-pie', '-Wall', '-Wextra', '-Werror',
                    str(ROOT / 'arch/x86_64/gamedisk_user.c'), '-o', str(elf)], check=True)
    return elf


# ------------------------------------------------------------------------------------------------------------ host
def case_host():
    c = 'host'
    image = WORK / 'host-games.img'; image.unlink(missing_ok=True); made.append(image)
    ok, rc, text = tool('games-disk', 'create', '--size', '64G', image=image)
    check(c, 'build.py games-disk create --size 64G', ok and image.is_file() and image.stat().st_size == 64 << 30, text)
    used = games.allocated(image); result['numbers']['host_bytes_of_empty_64G_image'] = used
    check(c, 'the new 64 GiB image is sparse (under 32 MiB on the host)', used < 32 << 20, used)
    ok, rc, text = tool('games-disk', 'create', image=image, expect=1)
    check(c, 'create never overwrites an existing image', ok and 'exists already' in text and image.stat().st_size == 64 << 30, text)
    ok, rc, text = tool('games-disk', 'create', '--size', '200M', image=WORK / 'tiny.img', expect=1)
    check(c, 'a size below 1 GiB is refused and leaves no file', ok and not (WORK / 'tiny.img').exists(), text)
    ok, rc, text = tool('games-disk', 'check', image=image)
    check(c, 'games-disk check: CLEAN', ok and 'CLEAN' in text, text)
    ok, rc, text = tool('games-disk', 'info', image=image)
    check(c, 'games-disk info: size, label, clean state', ok and 'nexus-games' in text and 'state        clean' in text and '64.0 GiB' in text, text)
    errors, replay, clean = image_state(image)
    check(c, 'checker: no errors, nothing to replay, cleanly closed', not errors and not replay and clean, (errors[:3], replay, clean))
    with open(image, 'rb') as f: f.seek(2 * 512); entry = f.read(128)
    check(c, 'partition type is Linux /home (never a root candidate) and named nexus-games',
          entry[:16] == games.LINUX_HOME.bytes_le and entry[56:56 + 22].decode('utf-16-le') == 'nexus-games', entry[:16].hex())
    # add: a file, a folder, names
    tree = make_tree(WORK / 'host-src' / 'My Game'); blob = WORK / 'host-src' / 'installer big.exe'; blob.write_bytes(b'MZ' + random.Random(7).randbytes(20 << 20))
    ok, rc, text = tool('games', 'add', blob, tree, image=image)
    check(c, 'games add FILE FOLDER', ok and '/games/incoming/My Game' in text and '/games/incoming/installer big.exe' in text, text)
    ok, rc, text = tool('games', 'list', image=image)
    check(c, 'games list shows both with sizes', ok and 'My Game/' in text and 'installer big.exe' in text and '(45 files)' in text, text)
    back = WORK / 'host-back'; shutil.rmtree(back, ignore_errors=True)
    ok, rc, text = tool('games', 'get', 'incoming/My Game', back, image=image); ok2, rc2, text2 = tool('games', 'get', 'incoming/installer big.exe', back, image=image)
    same = ok and ok2 and tree_hashes(back / 'My Game') == tree_hashes(tree) and sha(back / 'installer big.exe') == sha(blob)
    check(c, 'games get: the folder and the file come back identical (45 files, names with blanks and accents)', same, text + text2)
    check(c, 'the empty folder and the empty file exist on the image', (back / 'My Game' / 'empty folder').is_dir() and (back / 'My Game' / 'Data' / 'empty.dat').stat().st_size == 0)
    ok, rc, text = tool('games', 'add', blob, image=image, expect=1)
    check(c, 'adding the same name again is refused', ok and 'exists already' in text, text)
    blob2 = WORK / 'host-src' / 'v2.exe'; blob2.write_bytes(b'MZ' + random.Random(8).randbytes(3 << 20))
    ok, rc, text = tool('games', 'add', blob2, '--as', 'installer big.exe', '--replace', image=image)
    shutil.rmtree(back); ok2, rc2, text2 = tool('games', 'get', 'incoming/installer big.exe', back, image=image)
    check(c, 'add --as NAME --replace replaces the file', ok and ok2 and sha(back / 'installer big.exe') == sha(blob2), text + text2)
    ok, rc, text = tool('games', 'remove', 'My Game/Data/Levels', image=image); ok2, rc2, text2 = tool('games', 'list', 'incoming/My Game/Data', image=image)
    check(c, 'games remove of a folder inside a folder', ok and ok2 and 'Levels' not in text2 and 'empty.dat' in text2, text + text2)
    ok, rc, text = tool('games', 'remove', '../lost+found', image=image, expect=1)
    check(c, 'remove cannot leave /games/incoming', ok and 'bad name' in text, text)
    ok, rc, text = tool('games', 'remove', 'no such thing', image=image, expect=1)
    check(c, 'removing a missing name fails with a clear message', ok and 'not on the games disk' in text, text)
    ok, rc, text = tool('games', 'remove', 'My Game', 'installer big.exe', image=image); ok2, rc2, text2 = tool('games', 'list', image=image)
    errors, replay, clean = image_state(image)
    check(c, 'after removing everything: empty list, image clean', ok and ok2 and '(empty)' in text2 and not errors and clean, (text, text2, errors[:3]))
    # not enough room
    small = new_image('host-small.img', '1G'); big = WORK / 'host-src' / 'too-big.bin'
    with open(big, 'wb') as f: f.seek((1100 << 20) - 1); f.write(b'\0')
    before = games.allocated(small)
    ok, rc, text = tool('games', 'add', big, image=small, expect=1); big.unlink()
    errors, replay, clean = image_state(small)
    check(c, 'a file larger than the free room is refused before anything is written', ok and 'not enough room' in text and games.allocated(small) - before < 1 << 20 and not errors and clean, text)
    # in use
    with open(small, 'r+b'):
        ok, rc, text = tool('games', 'list', image=small, expect=1)
        said = []; options = games.launcher_options(path=small, say=said.append)
    check(c, 'while another program holds the image the tools refuse', ok and 'in use' in text, text)
    check(c, 'while another program holds the image the launcher does not attach it', options == [] and said and 'open in another program' in said[0], said)
    # launcher
    said = []; options = games.launcher_options(path=small, say=said.append)
    check(c, 'launcher: a games image becomes a second NVMe disk', options == ['-drive', 'if=none,id=games,format=raw,file=%s' % small, '-device', 'nvme,serial=nexus-games,drive=games'] and not said, (options, said))
    check(c, 'launcher --legacy-devices: the second IDE disk', games.launcher_options(True, path=small, say=said.append) == ['-drive', 'format=raw,if=ide,index=1,file=%s' % small])
    said = []; missing = games.launcher_options(path=WORK / 'no-such.img', say=said.append)
    check(c, 'launcher: no image -> nothing attached, one line says games go to the system disk', missing == [] and len(said) == 1 and 'small system disk' in said[0], said)
    empty = WORK / 'host-empty.img'; empty.write_bytes(b''); made.append(empty); said = []
    check(c, 'launcher: an empty file is not attached', games.launcher_options(path=empty, say=said.append) == [] and 'empty or too small' in said[0], said)
    junk = WORK / 'host-junk.img'; junk.write_bytes(random.Random(3).randbytes(8 << 20)); made.append(junk); said = []
    check(c, 'launcher: a file that is not a games disk is not attached', games.launcher_options(path=junk, say=said.append) == [] and 'not a games disk' in said[0], said)
    ok, rc, text = tool('games', 'list', image=junk, expect=1)
    check(c, 'tools: a file that is not a games disk gives a message, no traceback', ok and 'Traceback' not in text and 'not a games disk' in text, text)
    os.chmod(small, stat.S_IREAD); said = []
    try:
        locked = games.launcher_options(path=small, say=said.append); ok, rc, text = tool('games', 'add', blob2, image=small, expect=1)
    finally: os.chmod(small, stat.S_IREAD | stat.S_IWRITE)
    check(c, 'launcher: a read-only file is not attached and the line says why', locked == [] and 'cannot be written' in said[0], said)
    check(c, 'tools: a read-only file is not edited', ok and 'read-only' in text, text)
    comma = new_image('host a,b.img', '1G'); options = games.launcher_options(path=comma, say=said.append)
    check(c, 'launcher: a comma in the path is doubled for the virtual machine', len(options) == 4 and options[1].endswith('host a,,b.img'), options)
    # the system-disk side: mount point + fstab line on a FAT32 image
    if (OUT / 'apps64.img').is_file():
        fat = WORK / 'host-fat.img'; shutil.copyfile(OUT / 'apps64.img', fat); made.append(fat)
        scratch = WORK / 'swap-line.txt'; scratch.write_bytes(b'/swapfile none swap sw 0 0\n')
        assert fatput.edit(['fatput', str(fat), 'put', str(scratch), 'etc/fstab']) == 0
        added = gameplay.install(fat); again = gameplay.install(fat)
        record, rows, line, folder, free = gameplay.status(fat)
        d = gameplay.Disk(fat, readonly=True); text = d.read('etc/fstab').decode(); d.close()
        check(c, 'gameplay_install: /games + the fstab line, the line that was there is kept', line and folder and text == '/swapfile none swap sw 0 0\n' + gameplay.FSTAB_LINE + '\n', text)
        check(c, 'gameplay_install: a second install changes nothing; the first cost under 320 KiB (the CA bundle is 224 KiB of it)', again == 0 and 0 < added < 327680, (added, again))
        gameplay.uninstall(fat)
        d = gameplay.Disk(fat, readonly=True); text = d.read('etc/fstab').decode(); gone = d.directory('games') is None and d.read(gameplay.RECORD) is None; d.close()
        check(c, 'gameplay_install uninstall: the fstab is as before, /games and the record are gone', text == '/swapfile none swap sw 0 0\n' and gone, text)
        try: refused = gameplay.install(ROOT / 'arch/x86_64/out/desktop64.img') and False
        except gameplay.InstallError as error: refused = 'refusing' in str(error)
        check(c, 'gameplay_install refuses the launcher\'s installed desktop disk', refused)
    shutil.rmtree(WORK / 'host-src', ignore_errors=True); shutil.rmtree(back, ignore_errors=True)


# ---------------------------------------------------------------------------------------------------------- kernel
def damaged(name, how):
    """A games-type volume with one kind of damage (each still has a valid GPT)."""
    path = new_image(name, '1G', label='bad-' + how[:10]); base, length = games.volume(path)
    fs = ext4lib.Ext4(str(path), writable=True, base=base, length=length); sb = fs.sb
    if how == 'feature':            # an incompatible feature this driver does not know (checksum correct)
        sb.incompat = sb.incompat | 0x10000; sb.checksum = fs.sb_csum(sb.raw); fs.f.seek(base + 1024); fs.f.write(sb.raw)
    elif how == 'journal':          # the journal superblock is not a journal superblock
        journal = ext4lib.journal_super(fs); fs.f.seek(base + journal['map'][0] * 4096); fs.f.write(random.Random(1).randbytes(4096))
    elif how == 'descriptors':      # the group descriptor table is noise
        fs.f.seek(base + 4096); fs.f.write(random.Random(2).randbytes(4096 * fs.gdt_blocks))
    elif how == 'rootdir':          # the root directory's first block is noise
        inode = fs.read_inode(2); first = next(iter(fs.file_blocks(inode)))[1]; fs.f.seek(base + first * 4096); fs.f.write(random.Random(4).randbytes(4096))
    elif how == 'inodes':           # the first inode table block (root, journal, lost+found inodes) is noise
        fs.f.seek(base + fs.gds[0].inode_table * 4096); fs.f.write(random.Random(5).randbytes(4096))
    elif how == 'superblock':       # magic right, everything else of the superblock noise
        raw = bytearray(random.Random(6).randbytes(1024)); raw[0x38:0x3A] = b'\x53\xef'; fs.f.seek(base + 1024); fs.f.write(raw)
    fs.f.close()
    if how == 'truncated':          # the file ends in the middle of the partition the GPT describes
        with open(path, 'r+b') as f: f.truncate(96 << 20)
    return path


def case_kernel(helper):
    c = 'kernel'
    wine_io_vm.quiet_wait()
    root = WORK / 'kernel-root.img'; shutil.copyfile(OUT / 'apps64-ext4.img', root); made.append(root)
    main = new_image('kernel-games.img', '2G'); other = new_image('kernel-other.img', '1G', label='other-vol')
    marker = WORK / 'other-marker.txt'; marker.write_bytes(b'other-volume'); games.add(other, [str(marker)]); marker.unlink()
    kinds = ['feature', 'journal', 'descriptors', 'superblock', 'inodes', 'rootdir', 'truncated']
    bad = [damaged('kernel-bad-%s.img' % how, how) for how in kinds]
    fat = WORK / 'kernel-fat.img'; shutil.copyfile(OUT / 'apps64.img', fat); made.append(fat)
    by = '/dev/disk/by-partuuid/'
    with open(fat, 'rb') as f: f.seek(32768 * 512 + 67); serial, = struct.unpack('<I', f.read(4))   # FAT32 volume serial -> /dev/disk/by-uuid/XXXX-XXXX
    fs = ext4lib.Writer(str(root)); fs.put_bytes(helper.read_bytes(), 'sbin/init', 0o755, 0, 0)
    fs.put_bytes(helper.read_bytes(), 'bin/gamedisk-root', 0o4755, 0, 0)   # init runs as the desktop user: the campaign needs uid 0
    config = 'games=%s%s other=%s%s fat=/dev/disk/by-uuid/%04X-%04X bad=%s\n' % (by, part_uuid(main), by, part_uuid(other), serial >> 16, serial & 0xFFFF, ','.join(by + part_uuid(b) for b in bad))
    fs.put_bytes(config.encode(), 'nexus/gamedisk-root.txt', 0o644, 0, 0); fs.put_bytes((gameplay.FSTAB_LINE + '\n').encode(), 'etc/fstab', 0o644, 0, 0)
    fs.ensure_dir(['games'], 0o755, 0, 0); fs.ensure_dir(['tmp'], 0o1777, 0, 0); fs.close()
    serial = WORK / 'kernel.log'; serial.unlink(missing_ok=True)
    cpu = ['-accel', 'whpx,kernel-irqchip=off', '-cpu', aurora_vm.CPU] if ACCEL == 'whpx' else ['-accel', 'tcg', '-cpu', 'max']
    drives = []
    # the kernel drives four NVMe controllers: root, games, other and the first damaged volume; the other six damaged
    # volumes sit on the SATA ports of the q35 AHCI controller, the FAT disk is a USB stick
    for name, path in [('root', root), ('games', main), ('other', other), ('bad0', bad[0])]:
        drives += ['-drive', f'if=none,id={name},file={path},format=raw', '-device', f'nvme,serial=nexus-{name},drive={name}']
    for i, path in enumerate(bad[1:7]):
        drives += ['-drive', f'if=none,id=bad{i + 1},file={path},format=raw', '-device', f'ide-hd,drive=bad{i + 1},bus=ide.{i}']
    drives += ['-device', 'qemu-xhci,id=xhci', '-drive', f'if=none,id=fat,file={fat},format=raw', '-device', 'usb-storage,bus=xhci.0,drive=fat']
    command = [aurora_vm.QEMU, '-machine', 'q35', *cpu, '-smp', '2', '-m', '2048', '-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on', '-boot', 'a',
               '-display', 'none', '-vga', 'none', '-device', 'virtio-vga', '-serial', f'file:{serial}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', *drives]
    (WORK / 'kernel.cmd.json').write_text(json.dumps([str(x) for x in command], indent=1))
    begun = time.time(); proc = subprocess.Popen([str(x) for x in command], stdout=(WORK / 'kernel-qemu.log').open('wb'), stderr=subprocess.STDOUT)
    try: nexus_paths.unthrottle(proc.pid)
    except Exception: pass   # noqa: BLE001
    try: rc = proc.wait(900 if ACCEL == 'whpx' else 3000)
    except subprocess.TimeoutExpired: proc.kill(); proc.wait(); rc = 'timeout'
    log = serial.read_text(errors='replace') if serial.exists() else ''
    result['numbers']['kernel_case_seconds'] = round(time.time() - begun, 1)
    check(c, 'the ext4 root is the root (the games volumes are never taken for it)', '[OK] EXT4: "nexus-root"' in log and 'GD ROOT fstab mount, two instances: ok' in log, log[-1500:])
    check(c, 'fstab mounted the games volume beside the ext4 root: two driver instances, POSIX behaviour as root', 'GD POSIX ok dir=/games/posix-root uid=0' in log, log[-1500:])
    check(c, 'one volume beside the root (EBUSY), unmount, another volume, mount again: data intact, no stale names', 'GD ROOT unmount, other volume, remount: ok' in log, log[-1500:])
    full = re.search(r'GD FILL bytes=(\d+) errno=(\d+) fsync_errno=(\d+)', log); room = re.search(r'GD ROOT full volume: ENOSPC, room back (\w+) after (\d+) ms', log)
    check(c, 'a full volume: write stops with ENOSPC (errno 28), the room is back after deleting', full and full.group(2) == '28' and room and room.group(1) == 'yes', (full and full.group(0), room and room.group(0)))
    if full: result['numbers']['fill_bytes_of_1G_volume'] = int(full.group(1))
    if room: result['numbers']['room_back_ms'] = int(room.group(2))
    refused = re.findall(r'GD ROOT damaged \S+ refused errno=(\d+)', log); mounted = re.findall(r'GD ROOT damaged \S+ mounted: ([^\r\n]*)', log)
    total = re.search(r'GD ROOT damaged volumes: (\d+) of (\d+) refused', log)
    check(c, 'every damaged volume (%s) is refused or fails cleanly, and the driver works afterwards' % ', '.join(kinds),
          total and int(total.group(2)) == len(kinds) and len(refused) + len(mounted) == len(kinds) and 'GD ROOT read-only and remount: ok' in log, (refused, mounted, log[-800:]))
    result['numbers']['damaged_volumes'] = {'refused_errno': refused, 'mounted_then': mounted}
    check(c, 'read-only mount (EROFS), remount read-write and back', 'GD ROOT read-only and remount: ok' in log, log[-800:])
    check(c, 'the whole campaign passed and the machine powered off', 'GD ROOT ALL PASSED' in log and rc in (0, 33) and 'power-off requested by pid 1' in log, (rc, log[-1500:]))
    check(c, 'no kernel fault, no failed assertion', 'KERNEL_FAULT' not in log and 'GDTEST FAIL' not in log and '!KR:' not in log, re.findall(r'[^\n]*(?:KERNEL_FAULT|GDTEST FAIL|!KR:)[^\n]*', log)[:5])
    errors, replay, clean = image_state(main)
    check(c, 'host: the games volume was unmounted cleanly at power-off (no journal to replay) and is consistent', not errors and not replay and clean, (errors[:5], replay, clean))
    ok, detail = verify_on_host(main, 'final.bin', 4 << 20, 13); ok2, detail2 = verify_on_host(main, 'root-data.bin', 24 << 20, 11)
    check(c, 'host: the files the guest wrote on it are there bit for bit', ok and ok2, (detail, detail2))
    errors, replay, clean = image_state(other); ok, detail = verify_on_host(other, 'other-data.bin', 8 << 20, 12)
    check(c, 'host: the second volume is consistent, has its own file and not the first one\'s', not errors and clean and ok, (errors[:5], replay, clean, detail))
    with games.Disk(other) as disk: stray = disk.fs.lookup('root-data.bin') or disk.fs.lookup('fill.bin') or disk.fs.lookup('after-delete.bin')
    check(c, 'host: nothing of the fill test is left on it', not stray)


# ------------------------------------------------------------------------------------------------------------ desk
def desk_files(script, helper, extra=None):
    """What a desk boot stages into the overlay: Aurora + the runner of the tree, the helper, and (if the disk has not
    been prepared with gameplay_install.py) the mount point and the fstab line."""
    files = wine_io_vm.tree_files(script); files['usr/bin/gamedisk'] = helper
    record, rows, line, folder, free = gameplay.status(args.disk)
    if not folder: files['games/.mount-point'] = b'the games disk is mounted here\n'
    if not line:
        d = gameplay.Disk(args.disk, readonly=True); current = d.read(gameplay.FSTAB); d.close()
        text = current.decode('utf-8', 'replace') if current else ''
        files['etc/fstab'] = text + ('' if not text or text.endswith('\n') else '\n') + gameplay.FSTAB_LINE + '\n'
    if extra: files.update(extra)
    return files


class Boot:
    def __init__(self, tag, script, helper, image, memory=3072, force=None):
        self.work = WORK / tag; self.servers = wine_host.HostServers(args.http_port, args.http_port + 1, WORK, WORK / 'up')
        said = []; options = force if force is not None else (games.launcher_options(path=image, say=said.append) if image else [])
        self.said = said; self.options = options; self.begun = time.time(); self.text = None
        self.vm = wine_io_vm.IoVm(self.work, args.disk, desk_files(script.text(), helper), args.qmp_port, accel=ACCEL, smp=4, memory=memory, audio=None, extra=options)
        self.c = wine_io_vm.Conductor(self.vm, self.servers)

    def log(self): return self.text if self.text is not None else self.vm.text()

    def output(self, tag):
        """What a runner command printed (the runner's lines are bytes: names are UTF-8)."""
        return '\n'.join(re.findall(r'\[64\] WR %s\| ([^\r\n]*)' % re.escape(tag), self.log())).encode('latin1', 'replace').decode('utf-8', 'replace')

    def cut(self):
        """Power cut: the VM process is ended without any flush."""
        self.vm.proc.kill(); self.vm.proc.wait(); self.end()

    def shutdown(self, seconds=150):
        """The user's way out: the power button twice (Aurora's dialog, then 'shut down now'); True when QEMU ended."""
        at = len(self.log())
        self.vm.q.cmd('system_powerdown'); opened = self.c.wait(r'AURORA POWER dialog open', 30, after=at)
        time.sleep(0.5); self.vm.q.cmd('system_powerdown')
        try: self.vm.proc.wait(seconds); ended = True
        except subprocess.TimeoutExpired: ended = False
        self.end(); return ended and bool(opened)

    def end(self):
        log = self.vm.text(); (WORK / (self.work.name + '.log')).write_text(log, encoding='latin1', errors='replace')
        self.vm.close(); self.servers.close(); shutil.rmtree(self.work, ignore_errors=True); self.text = log


def script_start(tag):
    s = wine_io_vm.Script(args.http_port); s.mark(tag + ' start')
    s.run('mounts', 30, '/bin/cat', '/proc/mounts'); s.run('who', 30, '/usr/bin/id', '-u')
    s.run('place', 30, '/usr/bin/stat', '-c', '%u:%g %a %F', '/games')
    return s


def case_desk(helper):
    c = 'desk'; size = int(args.big_gib * (1 << 30)) // 4096 * 4096
    image = WORK / 'desk-games.img'; image.unlink(missing_ok=True); made.append(image)
    began = time.time(); games.create(image, games.parse_size(args.size), quiet=True); result['numbers']['create_seconds'] = round(time.time() - began, 2)
    tree = make_tree(WORK / 'desk-src' / 'Game Folder', seed=5, files=60); blob = WORK / 'desk-src' / 'setup-blob.exe'; blob.write_bytes(b'MZ' + random.Random(9).randbytes(48 << 20))
    began = time.time(); games.add(image, [str(blob), str(tree)]); result['numbers']['host_add_seconds_48MiB_file_and_65_files'] = round(time.time() - began, 2)
    expected = {'./setup-blob.exe': sha(blob), **{'./Game Folder/' + k: v for k, v in tree_hashes(tree).items()}}
    # ---- boot 1
    s = script_start('B1')
    s.run('sums', 600, '/bin/sh', '-c', 'cd /games/incoming && find . -type f -exec sha256sum {} +')
    s.run('posix', 600, '/usr/bin/gamedisk', 'posix', '/games/posix-user')
    s.run('guestfile', 300, '/usr/bin/gamedisk', 'write', '/games/incoming/from-guest.bin', str(32 << 20), '21')
    s.run('big', 3600, '/usr/bin/gamedisk', 'write', '/games/big.bin', str(size), '5')
    s.run('df', 30, '/bin/df', '-k', '/games'); s.cmd('sync'); s.mark('B1 written')
    s.bg('saves', '/usr/bin/gamedisk', 'saveloop', '/games/saves'); s.gate('never', 1800)
    wine_io_vm.quiet_wait(); b = Boot('desk1', s, helper, image)
    check(c, 'launcher_options attaches the image without a remark', len(b.options) == 4 and not b.said, (b.options, b.said))
    ready = b.c.wait(r'\[64\] WR MARK B1 start', 300, after=0); result['numbers']['boot1_to_runner_seconds'] = round(time.time() - b.begun, 1)
    written = b.c.wait(r'\[64\] WR MARK B1 written', 3600, after=0)
    saved = b.c.wait(r'\[64\] GD SAVED 40\b', 300, after=0) if written else None
    time.sleep(0.35)   # somewhere inside the next saves
    reported = [int(n) for n in re.findall(r'\[64\] GD SAVED (\d+)', b.log())]; b.cut(); log = b.text
    last = max(reported) if reported else 0
    check(c, 'boot 1: the system disk stays the root with the games disk attached', re.search(r'\[64\] ROOT nvme0n1p1 \(MBR FAT32', log), re.findall(r'\[64\] ROOT[^\n]*', log))
    mount = re.search(r'\[OK\] EXT4: "nexus-games" (\d+) KiB', log)
    check(c, 'boot 1: the kernel mounts the games disk at /games from the fstab line', ready and mount and '[64] MOUNT /dev/nvme1n1p1 on /games type ext4 (rw)' in log, log[-600:] if not ready else re.findall(r'[^\n]*(?:EXT4|FSTAB|MOUNT)[^\n]*', log)[:8])
    check(c, 'boot 1: /proc/mounts lists it read-write, it belongs to the desktop user (1000:1000 755), the runner is uid 1000',
          re.search(r'/dev/nvme1n1p1 /games ext4 rw,', b.output('mounts')) and b.output('place').startswith('1000:1000 755 directory') and b.output('who').strip() == '1000', (b.output('mounts')[-300:], b.output('place'), b.output('who')))
    sums = {}
    for line in b.output('sums').splitlines():
        m = re.match(r'([0-9a-f]{64})\s+\*?(.+)$', line.strip())
        if m: sums[m.group(2)] = m.group(1)
    seen = {k: v for k, v in sums.items() if k != './from-guest.bin'}
    check(c, 'boot 1: all %d files added on the host have the same SHA-256 in the guest (names with blanks and accents)' % len(expected), seen == expected,
          (len(seen), len(expected), sorted(set(expected) ^ set(seen))[:5]))
    check(c, 'boot 1: POSIX behaviour as the desktop user (case, long names, links, modes, times, rename, > 4 GiB sparse file, mmap, 3000-entry folder)', 'GD POSIX ok dir=/games/posix-user uid=1000' in log, re.findall(r'[^\n]*GDTEST FAIL[^\n]*', log))
    speed = re.search(r'GD WROTE /games/big.bin bytes=(\d+) ms=(\d+) MBps=(\d+)', log)
    check(c, 'boot 1: a file of %.1f GiB is written' % (size / 2**30), speed and int(speed.group(1)) == size, log[-500:] if not speed else '')
    if speed: result['numbers']['big_write_MBps'] = int(speed.group(3)); result['numbers']['big_bytes'] = size
    check(c, 'boot 1: the save loop ran and the power was cut inside it (%d saves reported)' % last, saved and last >= 40)
    # ---- the host between the boots
    began = time.time(); errors, replay, clean = image_state(image); result['numbers']['host_check_seconds_after_cut'] = round(time.time() - began, 1)
    result['numbers']['journal_blocks_after_cut'] = replay; result['numbers']['host_bytes_after_boot1'] = games.allocated(image)
    check(c, 'host after the power cut: the volume is marked in use, and consistent once the journal is replayed', not errors and not clean, (errors[:5], replay, clean))
    ok, rc, text = tool('games-disk', 'info', image=image)
    check(c, 'host: games-disk info says it was not shut down cleanly', ok and ('not shut down cleanly' in text or 'in use or interrupted' in text), text)
    began = time.time(); ok, detail = verify_on_host(image, 'big.bin', size, 5); result['numbers']['host_verify_seconds'] = round(time.time() - began, 1)
    check(c, 'host: the big file is on the image bit for bit (read with the host tools)', ok, detail)
    # ---- boot 2
    s = script_start('B2')
    s.run('savecheck', 300, '/usr/bin/gamedisk', 'savecheck', '/games/saves', str(last))
    s.run('bigverify', 3600, '/usr/bin/gamedisk', 'verify', '/games/big.bin', str(size), '5')
    s.run('guestverify', 300, '/usr/bin/gamedisk', 'verify', '/games/incoming/from-guest.bin', str(32 << 20), '21')
    s.run('posix2', 600, '/usr/bin/gamedisk', 'posix', '/games/posix-after-replay')
    s.run('cleanup', 600, '/bin/rm', '-rf', '/games/big.bin', '/games/saves', '/games/posix-user', '/games/posix-after-replay')
    s.run('df', 30, '/bin/df', '-k', '/games'); s.cmd('sync'); s.mark('B2 done'); s.gate('hold', 600)
    wine_io_vm.quiet_wait(); b = Boot('desk2', s, helper, image)
    done = b.c.wait(r'\[64\] WR MARK B2 done', 3600, after=0); result['numbers']['boot2_seconds_to_done'] = round(time.time() - b.begun, 1)
    stopped = b.shutdown(); log = b.text
    replayed = re.search(r'\[EXT4\] JOURNAL REPLAY blocks=(\d+)', log)
    check(c, 'boot 2: the kernel replays the journal and mounts read-write', replayed and '[64] MOUNT /dev/nvme1n1p1 on /games type ext4 (rw)' in log, re.findall(r'[^\n]*(?:EXT4|FSTAB|MOUNT)[^\n]*', log)[:8])
    if replayed: result['numbers']['kernel_replayed_blocks'] = int(replayed.group(1))
    sc = re.search(r'GD SAVECHECK ok reported=(\d+) present=(\d+) beyond=(\d+)', log)
    check(c, 'boot 2: every save reported before the cut exists and is whole; nothing half-written under a save name', sc and int(sc.group(1)) == last, re.findall(r'[^\n]*SAVECHECK[^\n]*', log))
    if sc: result['numbers']['saves'] = {'reported': last, 'present': int(sc.group(2)), 'beyond_the_last_report': int(sc.group(3))}
    speed = re.search(r'GD VERIFIED /games/big.bin bytes=(\d+) ms=(\d+) MBps=(\d+)', log)
    check(c, 'boot 2: the big file verifies in the guest', speed and int(speed.group(1)) == size, re.findall(r'[^\n]*VERIF[^\n]*', log))
    if speed: result['numbers']['big_read_MBps'] = int(speed.group(3))
    check(c, 'boot 2: the file the guest wrote in boot 1 verifies, the volume takes the POSIX campaign again', 'GD VERIFIED /games/incoming/from-guest.bin' in log and 'GD POSIX ok dir=/games/posix-after-replay' in log, re.findall(r'[^\n]*GDTEST FAIL[^\n]*', log))
    check(c, 'boot 2: shut down through Aurora (power button twice): the VM ends, the volume is unmounted', done and stopped and '[64] MOUNT unmounted /games' in log, log[-800:])
    check(c, 'no kernel fault in either boot', 'KERNEL_FAULT' not in log and 'KERNEL_FAULT' not in (WORK / 'desk1.log').read_text(errors='replace'))
    errors, replay, clean = image_state(image)
    check(c, 'host after the shutdown: clean, nothing to replay', not errors and not replay and clean, (errors[:5], replay, clean))
    back = WORK / 'desk-back'; shutil.rmtree(back, ignore_errors=True)
    ok, rc, text = tool('games', 'get', 'incoming/from-guest.bin', back, image=image)
    same = ok and (back / 'from-guest.bin').read_bytes() == stream_words(0, (32 << 20) // 8, 21)
    check(c, 'host: games get reads the file the guest wrote', same, text); shutil.rmtree(back, ignore_errors=True)
    result['numbers']['host_bytes_after_cleanup'] = games.allocated(image)
    ok, rc, text = tool('games', 'remove', 'setup-blob.exe', image=image)
    check(c, 'host: games remove', ok, text)
    # ---- boot 3
    s = script_start('B3'); s.run('ls', 60, '/bin/ls', '-1', '/games/incoming'); s.run('touch', 60, '/bin/sh', '-c', 'echo third > /games/incoming/third.txt && cat /games/incoming/third.txt')
    s.cmd('sync'); s.mark('B3 done'); s.gate('hold', 600)
    wine_io_vm.quiet_wait(); b = Boot('desk3', s, helper, image)
    done = b.c.wait(r'\[64\] WR MARK B3 done', 600, after=0); stopped = b.shutdown(); log = b.text; listing = b.output('ls').split('\n')
    check(c, 'boot 3: the file removed on the host is gone in the guest, the others are there', done and 'setup-blob.exe' not in listing and 'from-guest.bin' in listing and 'Game Folder' in listing, listing)
    check(c, 'boot 3: no journal replay after a clean shutdown', 'JOURNAL REPLAY' not in log and stopped, re.findall(r'[^\n]*EXT4[^\n]*', log))
    errors, replay, clean = image_state(image)
    check(c, 'host at the end: clean', not errors and clean, (errors[:5], replay, clean))
    shutil.rmtree(WORK / 'desk-src', ignore_errors=True)


def case_broken(helper):
    c = 'broken'
    bad = damaged('broken-games.img', 'journal')
    base, length = games.volume(bad); fs = ext4lib.Writer(str(bad), base=base, length=length)   # under the label fstab looks for
    fs.sb.volume_name = b'nexus-games'.ljust(16, b'\0'); fs.close()
    force = ['-drive', 'if=none,id=games,format=raw,file=%s' % bad, '-device', 'nvme,serial=nexus-games,drive=games']
    for tag, options, label in (('broken1', force, 'a games disk whose journal is destroyed'), ('broken2', [], 'no games disk')):
        s = script_start(tag.upper()); s.run('ls', 60, '/bin/ls', '-la', '/games'); s.run('home', 60, '/bin/sh', '-c', 'echo ok > /home/nexus/.gd-probe && cat /home/nexus/.gd-probe && rm /home/nexus/.gd-probe')
        s.mark(tag.upper() + ' done'); s.gate('hold', 600)
        wine_io_vm.quiet_wait(); b = Boot(tag, s, helper, None, force=options)
        done = b.c.wait(r'\[64\] WR MARK %s done' % tag.upper(), 600, after=0); aurora = '[64] AURORA READY' in b.log(); b.cut(); log = b.text
        mounts = b.output('mounts'); home = b.output('home')
        check(c, '%s: the system starts (Aurora ready, the runner ran, the home folder is writable)' % label, done and aurora and home.strip().endswith('ok'), log[-800:])
        check(c, '%s: /games is not a mount, just the folder of the system disk' % label, ' /games ' not in mounts and 'KERNEL_FAULT' not in log, mounts[-300:])
        if options:
            check(c, 'the kernel says why the games disk is not mounted and goes on', '[64] EXT4 cannot mount' in log and '[64] FSTAB mount failed: /games' in log, re.findall(r'[^\n]*(?:EXT4|FSTAB)[^\n]*', log)[:6])
        else:
            check(c, 'without a games disk the boot log has no mount error (nofail)', 'FSTAB' not in log, re.findall(r'[^\n]*FSTAB[^\n]*', log)[:4])


try:
    helper = build_helper() if set(CASES) & {'kernel', 'desk', 'broken'} else None
    if set(CASES) & {'desk', 'broken'} and not args.disk: raise SystemExit('--disk is needed for the desk and broken cases')
    if 'host' in CASES: case_host()
    if 'kernel' in CASES: case_kernel(helper)
    if 'desk' in CASES: case_desk(helper)
    if 'broken' in CASES: case_broken(helper)
    failed = [x for x in checks if not x['ok']]
    result['passed'] = bool(checks) and not failed
finally:
    result['seconds'] = round(time.time() - started, 1)
    if not args.keep:
        for path in made:
            try: Path(path).unlink(missing_ok=True)
            except OSError as error: print('could not delete', path, error, flush=True)
    (WORK / 'result.json').write_text(json.dumps(result, indent=1))
failed = [x for x in checks if not x['ok']]
print('GAMES DISK %s: %d checks, %d failed, %.0f s; numbers %s' % ('PASS' if result['passed'] else 'FAIL', len(checks), len(failed), result['seconds'], json.dumps(result['numbers'])), flush=True)
sys.exit(0 if result['passed'] else 1)
