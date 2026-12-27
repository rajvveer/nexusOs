#!/usr/bin/env python3
"""Create offline NexusOS restore points and recover into new raw images."""
import argparse
from contextlib import closing
import hashlib
import os
from pathlib import Path
import struct
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import nexus_backup as backup  # noqa: E402

LIB = HERE.parents[1] / 'userland'
ext = backup.module(LIB / 'ext4lib.py')
fat = backup.module(LIB / 'fatput.py')
FOLDERS = ('Desktop', 'Documents', 'Downloads', 'Music', 'Pictures', 'Videos')


def inspect_image(path):
    """Require a clean desktop filesystem. Neither checker is allowed to repair it."""
    backup.checked(path)
    with backup.locked_reader(path) as stream:
        is_ext = backup.guest_folders(path, stream, (), None)
        if is_ext:
            check = ext.Checker(str(path), replay=False)
            with closing(check.fs):
                if check.fs.sb.state != ext.STATE_VALID:
                    raise ValueError('unclean ext4 image, shut down the guest cleanly')
                issues = check.run()
        else:
            _, report = backup.module(LIB / 'fatfsck.py').check(path)
            issues = report.problems
        if issues:
            raise ValueError(f'filesystem check failed on {path}: {issues[0]}')
    return is_ext


def point(source, repo):
    backup.separate(source, repo)
    backup.checked(source)
    before = backup.inventory(source)
    inspect_image(source)
    key = backup.create(source, repo)
    if before != backup.inventory(source):
        raise ValueError('source changed during recovery, keep the VM stopped')
    backup.verify(repo, [key])
    print('Verified restore point', key, flush=True)
    return key


def new_output(output, *others):
    backup.component(output.name)
    backup.separate(output, *others)
    backup.checked(output.parent, True)
    if os.path.lexists(output):
        raise ValueError('choose a new output image')


def publish(stage, output):
    # Never use replace() or POSIX rename() here. A path can appear during a long check.
    with stage.open('r+b') as f:
        if os.name != 'nt':
            os.fchmod(f.fileno(), 0o600)
        os.fsync(f.fileno())
    if os.name == 'nt':
        stage.rename(output)  # Windows rename fails when the destination exists.
    else:
        os.link(stage, output)  # Same filesystem. TemporaryDirectory removes the staging link.


def update_fat_space(fs):
    # FAT's cached free count must agree with the latest allocations, or be unknown.
    sector = struct.unpack_from('<H', fs.rd(0, 512), 48)[0]
    if 0 < sector < fs.rsv and fs.rd(sector * 512, 4) == b'RRaA':
        fs.wr(sector * 512 + 488, struct.pack('<II', fs.free_clusters(), 0xFFFFFFFF))


def rollback(repo, key, output, cancel_upgrade=False):
    new_output(output, repo)
    data = backup.manifest(repo, key)
    if data['dirs'] or len(data['files']) != 1:
        raise ValueError('select a whole-image restore point')
    item = data['files'][0]
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        folder = Path(tmp) / 'restore'
        backup.restore(repo, key, folder)
        stage = folder / item['path']
        with stage.open('rb') as f:
            for digest, size in backup.blocks(item):
                raw = f.read(size)
                match = raw == backup.ZERO[:size] if digest is None else backup.digest(raw) == digest
                if len(raw) != size or not match:
                    raise ValueError('restored image failed read-back verification')
            if f.read(1):
                raise ValueError('unexpected data after restored image')
        is_ext = inspect_image(stage)
        if cancel_upgrade:
            # A Settings-initiated point contains the still-pending request. Only edit the new copy.
            upgrade = backup.module(HERE / 'migrate_disk.py')
            if is_ext or upgrade.pending(stage) != 'upgrade':
                raise ValueError('the selected image has no pending FAT32 upgrade')
            with closing(fat.Fat32(str(stage))) as fs:
                fs.rm(upgrade.REQUEST)
                update_fat_space(fs)
            inspect_image(stage)
            if upgrade.pending(stage):
                raise ValueError('upgrade request still present in recovered image')
        publish(stage, output)
    print('Recovered', key, 'to', output)


def clone_base(pristine, stage):
    before = backup.inventory(pristine)
    source_hash = hashlib.sha256()
    target_hash = hashlib.sha256()
    with backup.locked_reader(pristine) as src, stage.open('xb') as dst:
        ext.sparse_file(dst)
        while raw := src.read(backup.BLOCK):
            source_hash.update(raw)
            if raw == backup.ZERO:
                dst.seek(len(raw), os.SEEK_CUR)
            else:
                dst.write(raw)
        ext.grow_file(dst, src.tell())
    with stage.open('rb') as f:
        while raw := f.read(backup.BLOCK):
            target_hash.update(raw)
    if before != backup.inventory(pristine) or source_hash.digest() != target_hash.digest():
        raise ValueError('pristine image changed or copy failed verification')


def copy_personal(source, stage, is_ext):
    expected = {}

    def put(name, raw):
        if name in expected:
            raise ValueError(f'duplicate personal path: {name}')
        expected[name] = None if raw is None else backup.digest(raw)
        path = backup.HOME + '/' + name
        parts = path.strip('/').split('/')
        if is_ext:
            if raw is None:
                dest.ensure_dir(parts, 0o700, uid=owner.uid, gid=owner.gid)
            else:
                if dest.lookup(path) is not None:
                    raise ValueError(f'file already exists in pristine image: {name}')
                dest.put_bytes(raw, path, 0o600, uid=owner.uid, gid=owner.gid)
        elif raw is None:
            dest.lookup_dir(parts, create=True)
        else:
            parent = dest.lookup_dir(parts[:-1])
            if dest.find_name(parent, parts[-1]):
                raise ValueError(f'file already exists in pristine image: {name}')
            first = dest.alloc((len(raw) + dest.cl_bytes - 1) // dest.cl_bytes)
            if first:
                dest.write_chain(first, raw)
            dest.create_entry(parent, parts[-1], 0x20, first, len(raw))

    dest = ext.Writer(str(stage)) if is_ext else fat.Fat32(str(stage))
    # Also close the raw handle if a full disk prevents the writer from flushing metadata.
    with closing(dest.f), closing(dest), backup.locked_reader(source) as stream:
        if is_ext:
            owner = dest.read_inode(dest.lookup(backup.HOME))
        backup.guest_folders(source, stream, FOLDERS, put, missing_ok=True)
        if not is_ext:
            dest.flush_fat()
            update_fat_space(dest)

    def verify(name, raw):
        if name in expected and expected.pop(name) != (None if raw is None else backup.digest(raw)):
            raise ValueError(f'personal file failed verification: {name}')

    with backup.locked_reader(stage) as stream:
        backup.guest_folders(stage, stream, FOLDERS, verify, missing_ok=True)
    if expected:
        raise ValueError(f'personal path missing after reset: {next(iter(expected))}')


def reset(source, pristine, repo, output, keep):
    new_output(output, source, pristine, repo)
    backup.checked(source)
    backup.checked(pristine)
    if source.samefile(pristine):
        raise ValueError('source and pristine image must be different files')
    before = backup.inventory(source)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        stage = Path(tmp) / 'reset.img'
        clone_base(pristine, stage)
        is_ext = inspect_image(stage)
        point(source, repo)
        if keep:
            copy_personal(source, stage, is_ext)
            inspect_image(stage)
        if before != backup.inventory(source):
            raise ValueError('source changed during reset, keep the VM stopped')
        publish(stage, output)
    print('Factory reset image ready at', output)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    for name, help_text in [('point', 'save and check a full image, optionally prepare a copy to update'),
                            ('rollback', 'restore a specific point to a new image'),
                            ('reset', 'save a point and create a new image from a clean installation')]:
        cmd = sub.add_parser(name, help=help_text)
        cmd.add_argument('--repo', type=Path, required=True, help='dedicated local backup repository')
        cmd.add_argument('--output', type=Path, required=name != 'point', help='new image in an existing directory')
        if name != 'rollback':
            cmd.add_argument('--source', type=Path, required=True, help='offline desktop disk image')
        if name == 'rollback':
            cmd.add_argument('--snapshot', required=True, help='exact restore point ID')
            cmd.add_argument('--cancel-upgrade', action='store_true', help='remove a pending FAT32 upgrade request on the restored copy')
        if name == 'reset':
            cmd.add_argument('--pristine', type=Path, required=True, help='trusted offline clean installation')
            cmd.add_argument('--keep-personal-files', action='store_true', help='copy ' + ', '.join(FOLDERS))
    args = parser.parse_args(argv)
    try:
        if args.command == 'point':
            if args.output:
                new_output(args.output, args.source, args.repo)
            key = point(args.source, args.repo)
            if args.output:
                rollback(args.repo, key, args.output)
        elif args.command == 'rollback':
            rollback(args.repo, args.snapshot, args.output, args.cancel_upgrade)
        else:
            reset(args.source, args.pristine, args.repo, args.output, args.keep_personal_files)
        return 0
    except (OSError, ValueError, struct.error, RecursionError, SystemExit) as error:
        print('Recovery error:', error, file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130


if __name__ == '__main__':
    sys.exit(main())
