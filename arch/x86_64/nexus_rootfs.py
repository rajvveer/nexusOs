"""Import a trusted, small Linux/amd64 root filesystem into a FAT32 desktop."""
import hashlib
import io
import json
from pathlib import Path
import tarfile

MAX_BYTES = 128 << 20
MAX_FILES = 4096
PREFIX = 'nexus/native-root'


def normalized(name):
    while name.startswith('./'):
        name = name[2:]
    parts = name.rstrip('/').split('/')
    if (len(name) > 200 or len(parts) > 24 or any(
            not p or p in ('.', '..') or p.endswith(('.', ' ')) or len(p) > 128
            or any(ord(c) < 32 or ord(c) > 126 or c in '\\:*?"<>|' for c in p)
            for p in parts)):
        raise ValueError('Unsupported root filesystem path ' + repr(name[:100]))
    return '/'.join(parts)


def read_archive(stream):
    data = {}
    total = 0
    with tarfile.open(fileobj=stream, mode='r:') as archive:
        for index, member in enumerate(archive):
            if index >= MAX_FILES:
                raise ValueError('Too many entries in root filesystem')
            if member.isdir() and member.name in ('', '.', './'):
                continue
            name = normalized(member.name)
            if name in data or not (member.isdir() or member.isreg()) or member.issparse():
                raise ValueError('Duplicate, link or unsupported entry ' + name)
            total += member.size
            if member.size < 0 or total > MAX_BYTES:
                raise ValueError('Root filesystem exceeds 128 MiB')
            data[name] = None if member.isdir() else archive.extractfile(member).read()
    return data


def payload(entries, name):
    name = normalized(name)
    data = entries.get(name)
    if data is None:
        raise ValueError('Missing Docker image member ' + name)
    if name.startswith('blobs/sha256/') and name[13:] != hashlib.sha256(data).hexdigest():
        raise ValueError('Docker blob checksum mismatch')
    return data


def apply_layer(tree, layer):
    # Whiteouts hide lower layers only, independent of archive entry order.
    for name, value in layer.items():
        folder, _, base = name.rpartition('/')
        if base.startswith('.wh.'):
            if value != b'':
                raise ValueError('Expected an empty whiteout')
            prefix = folder + '/' if folder else ''
            if base == '.wh..wh..opq':
                tree = {k: v for k, v in tree.items() if not k.startswith(prefix)}
            else:
                target = normalized(prefix + base[4:])
                tree = {k: v for k, v in tree.items() if k != target and not k.startswith(target + '/')}
    for name, value in layer.items():
        if not name.rsplit('/', 1)[-1].startswith('.wh.'):
            if value is not None:
                tree[name] = value
            elif name in tree:
                del tree[name]
    return tree


def flatten(archive):
    if archive.stat().st_size > MAX_BYTES:
        raise ValueError('Use a tar image up to 128 MiB')
    with archive.open('rb') as stream:
        outer = read_archive(stream)
    if 'manifest.json' not in outer or 'bin' in outer:
        return apply_layer({}, outer)
    try:
        records = json.loads(payload(outer, 'manifest.json'))
        if not isinstance(records, list) or len(records) != 1:
            raise ValueError('Use docker save with exactly one image')
        record = records[0]
        config = json.loads(payload(outer, record['Config']))
        if config['architecture'] != 'amd64' or config['os'] != 'linux':
            raise ValueError('Expected Linux/amd64')
        layers = record['Layers']
        digests = config['rootfs']['diff_ids']
        if not isinstance(layers, list) or not 1 <= len(layers) <= 32 or len(layers) != len(digests):
            raise ValueError('Invalid layer list')
        tree, total = {}, 0
        for name, digest in zip(layers, digests):
            data = payload(outer, name)
            total += len(data)
            if total > MAX_BYTES or digest != 'sha256:' + hashlib.sha256(data).hexdigest():
                raise ValueError('Invalid layer digest or compressed Docker layer')
            tree = apply_layer(tree, read_archive(io.BytesIO(data)))
        return tree
    except (KeyError, TypeError, AttributeError, RecursionError) as exc:
        raise ValueError('Invalid Docker image manifest') from exc


def files(source, engine):
    try:
        if source == 'busybox':
            with tarfile.open(engine.asset('busybox-static.apk'), ignore_zeros=True) as arc:
                tree = {'bin/busybox': arc.extractfile('bin/busybox.static').read()}
        else:
            tree = flatten(Path(source))
    except tarfile.TarError as exc:
        raise ValueError('Expected an uncompressed Docker save or export tar') from exc
    if not tree or len(tree) > MAX_FILES:
        raise ValueError('Expected between 1 and 4096 regular files')
    seen = {}
    for name in tree:
        parts = name.split('/')
        for n in range(1, len(parts)+1):
            path = '/'.join(parts[:n])
            if seen.setdefault(path.lower(), path) != path or (path in tree and path != name):
                raise ValueError('Ambiguous FAT path in image ' + name)
    result = {PREFIX + '/' + k: v for k, v in tree.items()}
    result['usr/bin/nexus-run'] = (
        '#!/bin/sh\nexec /bin/aurora-app isolate --root /' + PREFIX + ' "$@"\n').encode()
    return result
