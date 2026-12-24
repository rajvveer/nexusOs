"""The UEFI loader's update slots on a disk whose journal has not been replayed (arch/x86_64/uefi/abslot.c, no VM).

After a power cut the newest /boot/nexus is in the ext4 journal and only partly in place. The loader has to see the
volume as it will be after the replay. Here a small volume goes through a series of updates (each one a transaction), and
many disks are made of it as a cut could leave them: some transactions checkpointed, some complete in the log, the last
one torn; blocks of older transactions already home; the log anywhere in its ring; every tag format of jbd2; revoked
blocks (a folder's old block holds file data now); file data in the log too, with escaped blocks (Linux data=journal). On each disk the loader's code (tests/uefi_abslot_test.c) must read exactly the files of the last
complete transaction and choose the slot they name. Damaged logs must be survived.

    python -I tests/test_uefi_abslot.py [--disks 150] [--damaged 150] [--seed 1]
"""
from pathlib import Path
import argparse
import importlib.util
import os
import random
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('ext4lib', ROOT / 'userland/ext4lib.py')
ext4lib = importlib.util.module_from_spec(spec); spec.loader.exec_module(ext4lib)
ap = argparse.ArgumentParser(); ap.add_argument('--disks', type=int, default=150); ap.add_argument('--damaged', type=int, default=150)
ap.add_argument('--seed', type=int, default=1); args = ap.parse_args()
rng = random.Random(args.seed)
SIZE, B, MAGIC = 12 << 20, 4096, 0xC03B3998
KERNEL_MAGIC = struct.pack('<Q', int(next(l for l in (ROOT / 'arch/x86_64/boot_info.h').read_text('utf-8').splitlines() if '#define NEXUS_KERNEL_MAGIC' in l).split()[2].rstrip('ULul'), 0))
FEATURES = (0x12, 0x12, 0x12, 0x10, 0x00, 0x02, 0x08, 0x0A, 0x13)   # REVOKE 1, 64BIT 2, CSUM_V2 8, CSUM_V3 16; 0x12: ours


def be(*values): return struct.pack('>%dI' % len(values), *values)


def kernel(tag, size=30000): return KERNEL_MAGIC + struct.pack('<II', 2, 200) + (tag * 9000)[:size].encode()


def control(default, trial, nonce): return ('# boot slots\ndefault=%s\ntrial=%s\ntries=3\nnonce=%s\n' % (default, trial, nonce)).encode()


def counter(nonce, count): return ('NXBC1 nonce=%s count=%d' % (nonce, count)).encode().ljust(64, b'\n')


# the updates: each step is one transaction
def step(n, fs):
    def replace(path, data):
        try: fs.remove(path)
        except (KeyError, ValueError, FileNotFoundError): pass
        fs.put_bytes(data, path)
    slot, nonce = 'ba'[n % 2], '%016x' % (n * 0x1234567)
    if n % 3 == 0:   # a new slot
        for name, data in (('kernel.bin', kernel('kernel %d ' % n, 20000 + 5000 * n)), ('init', be(MAGIC) + b'init %d ' % n * 3000), ('VERSION', b'1.%d\n' % n)): replace('/boot/nexus/slot-%s/%s' % (slot, name), data)
        for i in range(12): replace('/var/log/entry-%d-%d' % (n, i), os.urandom(50))
    elif n % 3 == 1: replace('/boot/nexus/bootcount', counter(nonce, 0))
    else: replace('/boot/nexus/bootctl', control('ab'[(n // 3) % 2], 'ba'[(n // 3) % 2], '%016x' % ((n - 1) * 0x1234567)))


PATHS = ['/boot/nexus/' + p for p in ('bootctl', 'bootcount', 'slot-a/kernel.bin', 'slot-a/init', 'slot-a/VERSION', 'slot-b/kernel.bin', 'slot-b/init', 'slot-b/VERSION', 'slot-b/BOOTX64.EFI')] + ['/var/log/entry-3-7', '/var/log/entry-9-11']


def make_disk(versions, live, homes, jmap, uuid, done, complete, torn, features, start, sequence, journaled):
    """versions[k]: the volume's blocks after transaction k (a dict of the changed ones on top of versions[0]); `done`
    transactions are checkpointed, those up to `complete` are whole in the log, `torn`: the next one lacks its commit.
    Returns the image and the number of revoked blocks."""
    image = bytearray(homes[done]); log = {}; at = start; logged, revokes = set(), 0; length, first = len(jmap), 1
    seed = ext4lib.crc32c(0xFFFFFFFF, uuid); v3, sums, wide = features & 16, features & 24, features & 2

    def put(block):
        nonlocal at
        log[at] = bytes(block).ljust(B, b'\0'); at = at + 1 if at + 1 < length else first
    last = min(complete + (1 if torn else 0), len(versions) - 1)
    for k in range(done + 1, last + 1):
        data, meta = versions[k]
        if journaled: data, meta = {}, {**meta, **data}
        for block, content in data.items():   # ordered mode: file data is in place first
            if k <= complete or block not in live[complete]: image[block * B:block * B + B] = content   # (the kernel does not reuse a block freed in the log)
        copies = dict(meta); seq = sequence + k - done - 1; budget = None
        if k > complete: budget = rng.randrange(0, len(copies) + 2)   # the torn one: some of its blocks
        gone = [b for b in data if b in logged]   # file data now: their older copies in the log do not count any more
        for i in range(0, len(gone), 5):
            entries = b''.join(struct.pack('>Q', b) if wide else be(b) for b in gone[i:i + 5]); put(be(MAGIC, 5, seq, 16 + len(entries)) + entries)
        logged -= set(gone); logged |= set(copies); revokes += len(gone); features |= 1 if gone else 0
        pending = list(copies.items())
        while pending:
            count = min(len(pending), rng.choice((1, 3, 17, 200))); part, pending = pending[:count], pending[count:]
            tag = 16 if v3 else (12 if wide else 8) + (2 if features & 8 else 0); limit = B - (4 if sums else 0); body = bytearray(be(MAGIC, 1, seq)); writes = []
            for i, (home, content) in enumerate(part):
                full = len(body) + 2 * (tag + 16) > limit; flags = (2 if i else 0) | (8 if full or i + 1 == len(part) else 0)
                if content[:4] == be(MAGIC): flags |= 1; content = bytes(4) + content[4:]
                check = ext4lib.crc32c(ext4lib.crc32c(seed, be(seq)), content)
                if v3: body += be(home & 0xFFFFFFFF, flags, home >> 32, check)
                else: body += struct.pack('>IHH', home & 0xFFFFFFFF, check & 0xFFFF, flags) + (be(home >> 32) if wide else b'') + (b'\0\0' if features & 8 else b'')
                if not flags & 2: body += uuid
                writes.append(content)
                if full: pending = part[i + 1:] + pending; break
            block = bytes(body).ljust(B, b'\0')
            if sums: block = block[:-4] + be(ext4lib.crc32c(seed, block[:-4] + bytes(4)))
            for write in [block, *writes]:
                if budget is not None:
                    if not budget: break
                    budget -= 1
                put(write)
            if budget == 0: break
        if k <= complete:
            commit = be(MAGIC, 2, seq).ljust(B, b'\0')
            if sums: commit = commit[:16] + be(ext4lib.crc32c(seed, commit)) + commit[20:]
            put(commit)
            for home, content in copies.items():   # written home early, as the kernel does when a block is used again
                if k < complete and rng.random() < 0.4: image[home * B:home * B + B] = content
    if complete > done or torn:
        flags, = struct.unpack_from('<I', image, 1024 + 0x60); struct.pack_into('<I', image, 1024 + 0x60, flags | 4)
        if struct.unpack_from('<I', image, 1024 + 0x64)[0] & 0x400:   # metadata_csum: the superblock's own
            struct.pack_into('<I', image, 1024 + 0x3FC, ext4lib.crc32c(0xFFFFFFFF, bytes(image[1024:1024 + 0x3FC])))
    for j, content in log.items(): image[jmap[j] * B:jmap[j] * B + B] = content
    head = bytearray(image[jmap[0] * B:jmap[0] * B + 1024]); struct.pack_into('>II', head, 0x18, sequence, start if log else 0); struct.pack_into('>I', head, 0x28, features)
    head[0x50] = 4 if sums else 0; head[0xFC:0x100] = bytes(4)
    if sums: struct.pack_into('>I', head, 0xFC, ext4lib.crc32c(0xFFFFFFFF, bytes(head)))
    image[jmap[0] * B:jmap[0] * B + 1024] = head
    return image, revokes


def contents(path, replay=True):
    checker = ext4lib.Checker(str(path), replay=replay); fs = checker.fs; found = {}
    for p in PATHS:
        try: found[p] = fs.read_file(fs.read_inode(fs.lookup(p)))
        except (KeyError, ValueError, FileNotFoundError, TypeError): found[p] = None
    return checker, found


def state(path):
    checker, found = contents(path); checker.fs.close(); return found


def loader(program, image, folder):
    result = subprocess.run([str(program), str(image), str(folder), *PATHS], capture_output=True, text=True, timeout=60)
    if result.returncode: raise SystemExit('the loader code failed (%d): %s%s' % (result.returncode, result.stdout[-1500:], result.stderr[-1500:]))
    lines = result.stdout.splitlines(); files = {}
    for i, p in enumerate(PATHS): files[p] = (folder / str(i)).read_bytes() if any(l.startswith('FILE %s ' % p) for l in lines) else None
    return files, lines


def choice(files):
    """What the loader has to do with these files: (command line options, the kernel's path or None)."""
    values = dict(l.split('=', 1) for l in files['/boot/nexus/bootctl'].decode().splitlines() if '=' in l)
    seen, count = files['/boot/nexus/bootcount'].decode().split()[1:3]; count = int(count[6:]) if seen[6:] == values['nonce'] else 0
    slot, options = values['default'], []
    if count < 3: slot = values['trial']; options += ['nexus.trial=' + values['nonce'], 'nexus.try=%d' % (count + 1)]
    else: options.append('nexus.rollback=' + values['trial'])
    options.append('nexus.slot=' + slot); path = '/boot/nexus/slot-%s/kernel.bin' % slot
    if not files[path] and count < 3: options += ['nexus.rollback=' + slot, 'nexus.slot=' + values['default']]; path = '/boot/nexus/slot-%s/kernel.bin' % values['default']
    return ' '.join(options), path if files[path] else None


with tempfile.TemporaryDirectory(prefix='nexus-abslot-', ignore_cleanup_errors=True) as directory:
    work = Path(directory); program = work / 'abslot.exe'; volume = work / 'volume.img'; folder = work / 'out'; folder.mkdir()
    subprocess.run([str(ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'), 'cc', '-target', 'x86_64-windows-gnu', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
                    '-Wno-unused-function', '-fsanitize=undefined', '-fno-sanitize-recover=all', str(ROOT / 'tests/uefi_abslot_test.c'), '-o', str(program)], check=True)
    ext4lib.mkfs(str(volume), SIZE, base=0, journal_blocks=1024)
    fs = ext4lib.Writer(str(volume), base=0, length=SIZE)
    for d in ('boot/nexus/slot-a', 'boot/nexus/slot-b', 'var/log'): fs.ensure_dir(d.split('/'))
    for n in (0, 1, 2): step(n, fs)
    fs.close()
    images, files = [volume.read_bytes()], [state(volume)]; fs = ext4lib.Ext4(str(volume)); first_bits = bytes(fs.block_bitmap(0)); fs.close()
    steps = 14
    for n in range(3, 3 + steps):
        fs = ext4lib.Writer(str(volume), base=0, length=SIZE); step(n, fs); fs.close(); images.append(volume.read_bytes()); files.append(state(volume))
    fs = ext4lib.Ext4(str(volume), base=0, length=SIZE); jmap = ext4lib.journal_map(fs); uuid = ext4lib.journal_super(fs)['uuid']; fs.close()
    versions, live, inside = [({}, {})], [{b for b in range(SIZE // B) if first_bits[b >> 3] >> (b & 7) & 1}], set(jmap)
    for k in range(1, len(images)):
        volume.write_bytes(images[k]); fs = ext4lib.Ext4(str(volume), base=0, length=SIZE); plain = set()
        for p in PATHS + ['/var/log/entry-%d-%d' % (n, i) for n in range(0, 3 + steps, 3) for i in range(12)]:
            try: plain |= {b + i for _, b, count, _ in fs.file_blocks(fs.read_inode(fs.lookup(p))) for i in range(count)}
            except (KeyError, ValueError, FileNotFoundError, TypeError): pass
        bits = fs.block_bitmap(0); used_now = {b for b in range(SIZE // B) if bits[b >> 3] >> (b & 7) & 1}   # one group; the writer wipes freed blocks
        fs.close(); changed = {b: images[k][b * B:b * B + B] for b in used_now - inside if b not in live[-1] or images[k][b * B:b * B + B] != images[k - 1][b * B:b * B + B]}
        versions.append(({b: c for b, c in changed.items() if b in plain}, {b: c for b, c in changed.items() if b not in plain})); live.append(used_now)
    disk, wrong, stale, used, reads, revoked, ours = work / 'disk.img', 0, 0, 0, 0, 0, 0
    for n in range(args.disks):
        features = FEATURES[n % len(FEATURES)]; done = rng.randrange(0, steps); complete = rng.randrange(done, steps + 1); torn = rng.random() < 0.6 and complete < steps
        journaled = rng.random() < 0.3
        start = rng.choice((1, len(jmap) - 1, rng.randrange(1, len(jmap)))); sequence = rng.choice((1, 0xFFFFFFF0, rng.randrange(1, 1 << 32)))
        image = make_disk(versions, live, images, jmap, uuid, done, complete, torn, features, start, sequence, journaled); disk.write_bytes(image[0]); revoked += bool(image[1])
        what = 'disk %d: features %#x, log of transactions %d-%d%s at block %d, sequence %#x%s' % (n, features, done + 1, complete, ' and a torn one' if torn else '', start, sequence, ', data in the log' if journaled else ', %d revoked' % image[1])
        if features == 0x12:   # ours: the disk is what it should be: the host checker replays it and finds the same files
            checker, replayed = contents(disk); errors = checker.run(); checker.fs.close()
            assert not errors and replayed == files[complete], (what, errors[:5], [p for p in PATHS if replayed[p] != files[complete][p]])
            try: plain, found = contents(disk, replay=False)
            except (ValueError, IndexError): stale += 1
            else: plain.fs.close(); stale += found != files[complete]
            ours += 1
        found, lines = loader(program, disk, folder); options, path = choice(files[complete])
        bad = [p for p in PATHS if found[p] != files[complete][p]]
        chosen = (folder / 'kernel').read_bytes() if any(l.startswith('KERNEL ') for l in lines) else None
        if bad or ('OPTIONS ' + options) not in lines or chosen != (files[complete][path] if path else None):
            wrong += 1; print('FAIL', what, bad, options, path, [l for l in lines if l.startswith(('OPTIONS', 'KERNEL', 'FACTORY', '[uefi]'))], flush=True)
        used += any('A/B ext4 journal' in l for l in lines); reads = max(reads, int(lines[-1].split()[1]))
        (folder / 'kernel').unlink(missing_ok=True)
        assert ('A/B ext4 journal' in ' '.join(lines)) == (complete > done), what
    assert not wrong, '%d of %d disks were read wrongly' % (wrong, args.disks)
    print('PASS %d disks read as after the replay of their journal (%d had something in it, %d with revoked blocks); at most %d disk reads for a choice' % (args.disks, used, revoked, reads))
    print('     without the journal %d of %d disks would have shown other files' % (stale, ours))
    for n in range(args.damaged):   # the journal's blocks and its superblock overwritten in places: any answer, but an answer
        image, _ = make_disk(versions, live, images, jmap, uuid, 0, steps, False, rng.choice(FEATURES), 1, 7, rng.random() < 0.3)
        for _ in range(rng.choice((1, 4, 40))):
            block = jmap[rng.choice((0, 0, 1, rng.randrange(1, 120)))]; offset = rng.randrange(0, rng.choice((64, B)))
            image[block * B + offset] = rng.choice((0, 255, rng.randrange(256)))
        disk.write_bytes(image); loader(program, disk, folder)
    print('PASS %d damaged journals survived' % args.damaged)
print('PASS UEFI loader: update slots behind an ext4 journal')
