#!/usr/bin/env python3
"""NexusOS core update bundles (kernel + Aurora + UEFI loader) for nexus-update's A/B slots.

    python -I arch/x86_64/update_bundle.py release-key [--keydir DIR] [--uid UID] [--force]
    python -I arch/x86_64/update_bundle.py release OUT.nxu [--version V] [--keydir DIR] [--no-init] [--no-loader]
    python -I arch/x86_64/update_bundle.py publish-folder DIR [--version V] [--channel stable] [--note TEXT ...]
                                          [--notes FILE] [--bundle OUT.nxu] [--keydir DIR] [--no-init] [--no-loader]
    python -I arch/x86_64/update_bundle.py stage DIR --bundle OUT.nxu [--version V] [--channel stable] [--note TEXT ...]
                                          [--notes FILE] [--keydir DIR]
    python -I arch/x86_64/update_bundle.py preflight DIR [--version V] [--channel stable] [--keyring FILE]
    python -I arch/x86_64/update_bundle.py verify BUNDLE|DIR [--keyring arch/x86_64/keys/nexusos-update.pgp]
    python -I arch/x86_64/update_bundle.py keygen KEYDIR [--uid "NexusOS updates <updates@nexus.invalid>"]
    python -I arch/x86_64/update_bundle.py build OUT.nxu --version V (--key KEYDIR/update-key.json | --sign-command CMD)
                                          [--kernel out/kernel.bin] [--init out/desktop.elf] [--loader out/BOOTX64.EFI]
    python -I arch/x86_64/update_bundle.py show OUT.nxu

Release signing (the NexusOS release key):
  release-key   creates the release key ONCE: the private key goes to DIR (default: NEXUS_UPDATE_KEYDIR, else
                %USERPROFILE%\\.nexusos\\keys\\update; outside the tree, never on a NexusOS disk: back it up), its public
                keyring to arch/x86_64/keys/nexusos-update.pgp (+ .fingerprint), which sysinstall.py installs as
                /usr/share/keyrings/nexusos-update.pgp. An existing key is never replaced without --force (systems that
                trust the old key would refuse every later bundle).
  release       builds a release bundle of this tree's build: out/kernel.bin + its Secure Boot signature kernel.sig
                (made now with the kernel key of uefi/secureboot.py, SECUREBOOT_KEYDIR), out/desktop.elf, and the
                Secure Boot-signed loader (out/BOOTX64.EFI signed by the db key, checked against uefi/keys/db.der);
                signed with the release key after checking it is the one whose public half is in the tree; then
                verified like `verify`. The version is the one in arch/x86_64/RELEASE unless --version gives another.
  publish-folder  writes everything a release needs into DIR: the bundle (made like `release`, or an existing one with
                --bundle), the signed channel index, SHA256SUMS; checks the result like a system would and prints the
                files to upload. NexusOS systems find them at SOURCE/NAME (update.conf; the default is the newest
                GitHub release of the project). --note adds a line that people read before they install the update.
  stage         prepares a new directory from a signed bundle. Only a complete, checked release appears at DIR.
  preflight     checks the exact upload set, checksums, signatures, channel and version (defaults to stable and RELEASE).
                Needs only public keys. See docs/UPDATE_RELEASE.md.
  verify        checks a bundle the way a NexusOS system does: the MANIFEST signature against the keyring, every
                member's size + SHA-256, regular files only, and kernel.sig against uefi/keys/kernel.der. Given a
                folder: its channel indices and the bundles they name.

Channel index (nexusos-CHANNEL.txt with the detached signature nexusos-CHANNEL.txt.sig, the same kind as a MANIFEST's),
what `nexus-update check` reads:
  NexusOS-Channel: 1
  Channel: stable
  Version: <the offered version>
  Date: <UTC time of publishing, 2026-12-24T10:00:00Z; a system refuses an index older than one it has seen>
  Bundle: <file name next to the index> <bytes> <sha256>
  Notes: <one line of text>          (one or more)

Bundle (format 1): an uncompressed POSIX tar whose members are, in this order,
  MANIFEST       UTF-8 text:   NexusOS-Update: 1
                               Version: <version, dpkg ordering, [0-9A-Za-z.+~-]>
                               Built: <UTC time>
                               Signature: openpgp-detached
                               File: <name> <bytes> <sha256>     (one line per payload member)
  MANIFEST.sig   the signature of MANIFEST (here: a binary OpenPGP detached signature, RSA-3072/SHA-512)
  kernel.bin     the kernel (header NXKRNL64; the UEFI loader rejects anything else and rolls back)
  init           Aurora (/boot/nexus/slot-X/init, run as init when that slot boots)
  BOOTX64.EFI    the slot's UEFI loader (optional; the first-stage loader on the ESP starts it)
Only MANIFEST is signed; every payload is bound to it by size and SHA-256. On the system, nexus-update checks the
signature with VERIFY_COMMAND from /etc/nexus/update.conf (default: sqv --keyring /usr/share/keyrings/nexusos-update.pgp,
called as COMMAND SIGNATURE MANIFEST, exit status 0 = good). Another signature scheme only needs a different
"Signature:" value, a signer here (--sign-command "CMD" gets MANIFEST on stdin and writes the signature to stdout)
and a matching VERIFY_COMMAND; nothing else depends on the format.

keygen writes KEYDIR/update-key.json (private: keep it off the NexusOS disks) and KEYDIR/nexusos-update.pgp (the
public keyring to install as /usr/share/keyrings/nexusos-update.pgp).
"""
from pathlib import Path
import argparse
import hashlib
import importlib.util
import io
import re
import subprocess
import sys
import tarfile
import tempfile
import time
import zlib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
OUT = HERE / 'out'
MEMBERS = ('kernel.bin', 'kernel.sig', 'init', 'BOOTX64.EFI')
VERSION_RE = re.compile(r'[0-9][0-9A-Za-z.+~-]{0,63}')
CHANNEL_RE = re.compile(r'[a-z][a-z0-9-]{0,31}')
BUNDLE_NAME_RE = re.compile(r'[0-9A-Za-z][0-9A-Za-z._-]{0,120}\.nxu')
DATE_RE = re.compile(r'\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ')
BUNDLE_LIMIT, INDEX_SIG_LIMIT, MANIFEST_LIMIT = 1024 ** 3, 8192, 65536
INDEX_LIMIT, NOTES_LIMIT, NOTE_CHARS = 65536, 20, 300   # nexus-update reads no larger index


def release_version():
    """The version in arch/x86_64/RELEASE (installed as /usr/lib/nexus/release)."""
    value = (HERE / 'RELEASE').read_text().strip()
    if not VERSION_RE.fullmatch(value): raise SystemExit('arch/x86_64/RELEASE holds no version: %r' % value)
    return value


def default_keydir():
    import os
    value = os.environ.get('NEXUS_UPDATE_KEYDIR')
    return Path(value) if value else Path.home() / '.nexusos' / 'keys' / 'update'


TREE_KEYRING = HERE / 'keys' / 'nexusos-update.pgp'
KERNEL_CERT = HERE / 'uefi/keys/kernel.der'


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec); spec.loader.exec_module(value); return value


def private_file(path, text):
    """Write a private key file readable by its owner only (POSIX mode 0600; on Windows the folder is the user's own)."""
    import os
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, 'w') as f: f.write(text)


def openpgp_packets(data):
    """(tag, body) of each packet (new and old formats)."""
    out, i = [], 0
    while i < len(data):
        head = data[i]; i += 1
        if not head & 0x80: raise ValueError('not an OpenPGP packet')
        if head & 0x40:
            tag = head & 0x3F; first = data[i]; i += 1
            if first < 192: n = first
            elif first < 224: n = ((first - 192) << 8) + data[i] + 192; i += 1
            elif first == 255: n = int.from_bytes(data[i:i + 4], 'big'); i += 4
            else: raise ValueError('partial packet lengths are not used here')
        else:
            tag = (head >> 2) & 0x0F; kind = head & 3; size = {0: 1, 1: 2, 2: 4}.get(kind)
            if size is None: raise ValueError('indeterminate packet length')
            n = int.from_bytes(data[i:i + size], 'big'); i += size
        if i + n > len(data): raise ValueError('truncated packet')
        out.append((tag, data[i:i + n])); i += n
    return out


def openpgp_verify(keyring, signature, document):
    """True when `signature` (a binary v4 RSA/SHA-512 or SHA-256 detached signature of a binary document) was made by the
    first public key of `keyring`."""
    import hashlib as h
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import padding, rsa, utils
    from cryptography.exceptions import InvalidSignature
    keys = [b for t, b in openpgp_packets(keyring) if t == 6]
    sigs = [b for t, b in openpgp_packets(signature) if t == 2]
    if len(keys) < 1 or len(sigs) != 1: return False
    key, sig = keys[0], sigs[0]
    if key[0] != 4 or key[5] != 1: return False
    def mpi(buf, at):
        bits = int.from_bytes(buf[at:at + 2], 'big'); n = (bits + 7) // 8
        return int.from_bytes(buf[at + 2:at + 2 + n], 'big'), at + 2 + n
    n, at = mpi(key, 6); e, _ = mpi(key, at)
    if sig[0] != 4 or sig[1] != 0 or sig[2] != 1 or sig[3] not in (8, 10): return False
    hashed_len = int.from_bytes(sig[4:6], 'big'); head = sig[:6 + hashed_len]
    unhashed_len = int.from_bytes(sig[6 + hashed_len:8 + hashed_len], 'big'); at = 8 + hashed_len + unhashed_len
    left16 = sig[at:at + 2]; value, _ = mpi(sig, at + 2)
    algo = h.sha512 if sig[3] == 10 else h.sha256
    digest = algo(document + head + b'\x04\xff' + len(head).to_bytes(4, 'big')).digest()
    if digest[:2] != left16: return False
    public = rsa.RSAPublicNumbers(e, n).public_key()
    try:
        public.verify(value.to_bytes((n.bit_length() + 7) // 8, 'big'), digest, padding.PKCS1v15(),
                      utils.Prehashed(hashes.SHA512() if sig[3] == 10 else hashes.SHA256()))
        return True
    except InvalidSignature: return False


def verify_bundle(bundle, keyring, unsigned_kernel=False):
    """Raise SystemExit with the reason unless the bundle is one a NexusOS system would install; its version.
    unsigned_kernel: a kernel without the Secure Boot signature is fine (tests: they have no Secure Boot keys)."""
    problems = []
    if not 0 < Path(bundle).stat().st_size <= BUNDLE_LIMIT: raise SystemExit('bundle size outside client limits')
    with tarfile.open(bundle, 'r:') as tar:
        members = tar.getmembers(); names = [m.name for m in members]
        if any(not m.isreg() for m in members): problems.append('a member is not a regular file')
        if len(set(names)) != len(names): problems.append('duplicate members')
        if names[:2] != ['MANIFEST', 'MANIFEST.sig']: problems.append('MANIFEST and MANIFEST.sig must come first')
        if any(m.size > MANIFEST_LIMIT for m in members[:2]): problems.append('manifest or signature too large')
        if not ('kernel.bin' in names or 'init' in names): problems.append('no kernel or init')
        if 'kernel.sig' in names and 'kernel.bin' not in names: problems.append('kernel.sig without a kernel')
        if problems: raise SystemExit('bundle %s refused: %s' % (bundle, '; '.join(problems)))
        data = {m.name: tar.extractfile(m).read() for m in members if m.isreg()}
    manifest = data.get('MANIFEST', b'')
    if not openpgp_verify(Path(keyring).read_bytes(), data.get('MANIFEST.sig', b''), manifest): problems.append('the MANIFEST signature does not verify with ' + str(keyring))
    lines = manifest.decode('utf-8', 'replace').split('\n')
    versions = [l[9:] for l in lines if l.startswith('Version: ')]
    if len(versions) != 1 or not VERSION_RE.fullmatch(versions[0]): problems.append('expected one valid Version line')
    if not lines or lines[0] != 'NexusOS-Update: 1': problems.append('unknown bundle format')
    listed = {}
    for line in lines:
        if line.startswith('File: '):
            parts = line[6:].split(' ')
            if (len(parts) != 3 or parts[0] not in MEMBERS or parts[0] in listed or
                    not re.fullmatch('[1-9][0-9]{0,9}', parts[1]) or not re.fullmatch('[0-9a-f]{64}', parts[2])):
                problems.append('bad or duplicate File line'); continue
            listed[parts[0]] = (int(parts[1]), parts[2])
    for name in names:
        if name in ('MANIFEST', 'MANIFEST.sig'): continue
        if name not in MEMBERS: problems.append('unexpected member ' + name)
        elif name not in listed: problems.append(name + ' is not in the signed manifest')
        elif (len(data[name]), hashlib.sha256(data[name]).hexdigest()) != listed[name]: problems.append(name + ' does not match the manifest')
    for name in listed:
        if name not in data: problems.append(name + ' is listed but missing')
    if 'kernel.bin' in data:
        if 'kernel.sig' not in data:
            if not unsigned_kernel: problems.append('the kernel has no Secure Boot signature (kernel.sig)')
        else:
            from cryptography import x509
            from cryptography.hazmat.primitives import hashes
            from cryptography.hazmat.primitives.asymmetric import padding
            from cryptography.exceptions import InvalidSignature
            cert = x509.load_der_x509_certificate(KERNEL_CERT.read_bytes())
            try: cert.public_key().verify(data['kernel.sig'], data['kernel.bin'], padding.PKCS1v15(), hashes.SHA256())
            except InvalidSignature: problems.append('kernel.sig does not verify with uefi/keys/kernel.der')
    if problems: raise SystemExit('bundle %s refused: %s' % (bundle, '; '.join(problems)))
    version = versions[0]
    print('[update] %s verifies: version %s, %s' % (bundle, version, ', '.join(n for n in names if n not in ('MANIFEST', 'MANIFEST.sig'))))
    return version


def index_text(channel, version, date, bundle, data, notes):
    lines = ['NexusOS-Channel: 1', 'Channel: ' + channel, 'Version: ' + version, 'Date: ' + date,
             'Bundle: %s %d %s' % (bundle, len(data), hashlib.sha256(data).hexdigest())]
    return ('\n'.join(lines + ['Notes: ' + n for n in notes]) + '\n').encode()


def read_index(text):
    """The fields of a channel index as nexus-update reads them (the first line of a kind counts); SystemExit: malformed."""
    lines = text.decode('utf-8', 'replace').split('\n'); fields = {}
    if lines[0] != 'NexusOS-Channel: 1' or len(text) > INDEX_LIMIT: raise SystemExit('not a NexusOS channel index')
    for line in lines[1:]:
        key, colon, value = line.partition(': ')
        if colon: fields.setdefault(key, value)
    parts = fields.get('Bundle', '').split(' ')
    if len(parts) != 3: raise SystemExit('channel index: bad Bundle')
    name, size, sha = parts
    for what, ok in (('Channel', CHANNEL_RE.fullmatch(fields.get('Channel', ''))), ('Version', VERSION_RE.fullmatch(fields.get('Version', ''))),
                     ('Date', DATE_RE.fullmatch(fields.get('Date', ''))),
                     ('Bundle', BUNDLE_NAME_RE.fullmatch(name) and re.fullmatch('[1-9][0-9]{0,9}', size) and int(size) <= BUNDLE_LIMIT and re.fullmatch('[0-9a-f]{64}', sha))):
        if not ok: raise SystemExit('channel index: bad ' + what)
    return {'channel': fields['Channel'], 'version': fields['Version'], 'date': fields['Date'], 'bundle': name, 'size': int(size), 'sha256': sha,
            'notes': [l[7:] for l in lines if l.startswith('Notes: ')]}


def verify_folder(folder, keyring, unsigned_kernel=False):
    """Check every channel index of a release folder with its bundle; the indices."""
    found = []
    for path in sorted(Path(folder).glob('nexusos-*.txt')):
        if path.stat().st_size > INDEX_LIMIT: raise SystemExit('channel index too large')
        text, signature = path.read_bytes(), path.with_name(path.name + '.sig')
        if signature.is_file() and signature.stat().st_size > INDEX_SIG_LIMIT: raise SystemExit('channel signature too large')
        if not signature.is_file() or not openpgp_verify(Path(keyring).read_bytes(), signature.read_bytes(), text):
            raise SystemExit('%s: the signature does not verify with %s' % (path, keyring))
        index = read_index(text); bundle = Path(folder) / index['bundle']
        if path.name != 'nexusos-%s.txt' % index['channel']: raise SystemExit('%s is the index of channel %s' % (path, index['channel']))
        if not bundle.is_file(): raise SystemExit('%s names %s, which is not in the folder' % (path, bundle.name))
        if bundle.stat().st_size != index['size']: raise SystemExit('%s does not match its index (size)' % bundle)
        if file_sha256(bundle) != index['sha256']: raise SystemExit('%s does not match its index (SHA-256)' % bundle)
        version = verify_bundle(bundle, keyring, unsigned_kernel)
        if version != index['version']: raise SystemExit('%s offers %s, the bundle is %s' % (path, index['version'], version))
        print('[update] channel %s: version %s of %s' % (index['channel'], index['version'], index['date'])); found.append(index)
    if not found: raise SystemExit('no channel index (nexusos-CHANNEL.txt) in %s' % folder)
    return found


def release_files(channel, version):
    if not CHANNEL_RE.fullmatch(channel) or not VERSION_RE.fullmatch(version): raise SystemExit('bad channel or version')
    # The release host renames + and ~ to dots. Bind the index to the final file name.
    name = 'nexusos-%s.nxu' % re.sub('[^0-9A-Za-z.-]', '.', version)
    index = 'nexusos-%s.txt' % channel
    return [name, index, index + '.sig']


def file_sha256(path):
    digest = hashlib.sha256()
    with path.open('rb') as source:
        for chunk in iter(lambda: source.read(1 << 20), b''): digest.update(chunk)
    return digest.hexdigest()


def sums(folder, files):
    return ''.join('%s  %s\n' % (file_sha256(folder / f), f) for f in files).encode()


def check_trial(bundle):
    # abslot.c immediately rolls back a missing or unusable trial kernel, even on a machine with a factory kernel.
    z = module('nexus_update_image', HERE / 'zimage.py')
    with tarfile.open(bundle, 'r:') as tar:
        if 'kernel.bin' not in tar.getnames(): raise SystemExit('a trial boot needs a kernel')
        if tar.getmember('kernel.bin').size > z.KERNEL_LIMIT - z.LOAD: raise SystemExit('kernel too large for the loader')
        image = tar.extractfile('kernel.bin').read()
        try:
            at, h = z.find_header(image)
            if (h['version'] not in (1, 2) or h['header_size'] < z.V1_SIZE or h['load'] != z.LOAD or
                    h['trampoline'] % 4096 or h['trampoline'] >= z.LOAD or h['memory_end'] > z.KERNEL_LIMIT or
                    h.get('image_size', len(image)) + z.LOAD > h['memory_end']):
                raise ValueError('invalid kernel header')
            if h['version'] == 2 and h['header_size'] >= z.V2.size and (
                    at + z.V2.size > len(image) or h['reloc_offset'] + h['reloc_size'] > len(image) or
                    (h['cmdline_offset'] and h['cmdline_offset'] + z.CMDLINE_MAX > len(image))):
                raise ValueError('invalid kernel metadata')
            if not z.LOAD <= h['entry64'] < z.LOAD + len(z.unpack(image)): raise ValueError('invalid kernel entry')
        except (ValueError, zlib.error) as e: raise SystemExit('unusable trial kernel: %s' % e) from e
        if 'BOOTX64.EFI' in tar.getnames():
            if tar.getmember('BOOTX64.EFI').size > (8 << 20): raise SystemExit('slot loader exceeds 8 MiB')
            if not __debug__: raise SystemExit('loader verification requires Python without -O')
            efi = module('nexus_update_sbefi', HERE / 'uefi/secureboot_efi.py')
            with tempfile.TemporaryDirectory() as temp:
                path = Path(temp) / 'BOOTX64.EFI'
                path.write_bytes(tar.extractfile('BOOTX64.EFI').read())
                try: efi.verify_pe(path, HERE / 'uefi/keys/db.der')
                except (AssertionError, ValueError, IndexError, efi.struct.error) as e:
                    raise SystemExit('invalid slot loader: %s' % e) from e


def preflight(folder, channel, version, keyring):
    """The exact files for one release. A complete multi-channel archive still uses verify."""
    files = release_files(channel, version)
    expected = files + ['SHA256SUMS']
    if folder.is_symlink() or not folder.is_dir(): raise SystemExit('expected a release directory')
    paths = list(folder.iterdir())
    if set(p.name for p in paths) != set(expected) or any(p.is_symlink() or not p.is_file() for p in paths):
        raise SystemExit('release must contain exactly these regular files: ' + ', '.join(expected))
    index, = verify_folder(folder, keyring)
    if (index['channel'], index['version'], index['bundle']) != (channel, version, files[0]):
        raise SystemExit('wrong release channel, version or bundle name')
    if not any(n.strip() for n in index['notes']): raise SystemExit('missing release notes')
    check_trial(folder / files[0])
    expected_sums = sums(folder, files)
    checksums = folder / 'SHA256SUMS'
    if checksums.stat().st_size != len(expected_sums) or checksums.read_bytes() != expected_sums:
        raise SystemExit('SHA256SUMS does not match the release')
    return expected


def stage(folder, channel, version, bundle, notes, sign, keyring):
    """Keep partial output private and never mix a new release with old files."""
    if folder.exists() or folder.is_symlink(): raise SystemExit('%s exists: stage in a new directory' % folder)
    folder.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=folder.parent, prefix='.nexus-stage-') as temp:
        ready = Path(temp) / 'release'
        write_folder(ready, channel, version, bundle, notes, sign)
        files = preflight(ready, channel, version, keyring)
        ready.rename(folder)
    return files


def publish_folder(folder, channel, version, bundle, notes, sign, keyring, unsigned_kernel=False):
    """The release folder: bundle, signed index, SHA256SUMS; the names of the files to upload."""
    files = write_folder(folder, channel, version, bundle, notes, sign)
    verify_folder(folder, keyring, unsigned_kernel)
    return files


def write_folder(folder, channel, version, bundle, notes, sign):
    if not 0 < Path(bundle).stat().st_size <= BUNDLE_LIMIT: raise SystemExit('bundle size outside client limits')
    if not CHANNEL_RE.fullmatch(channel): raise SystemExit('bad channel %r (lower case letters, digits, -)' % channel)
    notes = [' '.join(n.split()) for n in notes if n.strip()]
    if not notes: raise SystemExit('say what is new: --note "..." (or --notes FILE); people read it before they install the update')
    if len(notes) > NOTES_LIMIT or any(len(n) > NOTE_CHARS or not n.isprintable() for n in notes):
        raise SystemExit('notes: at most %d lines of at most %d printable characters' % (NOTES_LIMIT, NOTE_CHARS))
    folder.mkdir(parents=True, exist_ok=True)
    files = release_files(channel, version)
    name, index = files[0], folder / files[1]
    date = time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())
    if index.is_file():
        old = read_index(index.read_bytes())
        if old['date'] > date: raise SystemExit("the clock of this computer is behind the last index in the folder (%s): systems would refuse the new one as a replay" % old['date'])
        print('[update] replaces version %s of %s in channel %s' % (old['version'], old['date'], channel))
    data = Path(bundle).read_bytes()
    if Path(bundle).resolve() != (folder / name).resolve(): (folder / name).write_bytes(data)
    text = index_text(channel, version, date, name, data, notes)
    index.write_bytes(text); index.with_name(index.name + '.sig').write_bytes(sign(text))
    (folder / 'SHA256SUMS').write_bytes(sums(folder, files))
    return files + ['SHA256SUMS']


def pgp():
    spec = importlib.util.spec_from_file_location('nexus_pgp_sign', ROOT / 'tests/pgp_sign.py')
    module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module); return module


def manifest_text(version, payloads):
    lines = ['NexusOS-Update: 1', 'Version: ' + version, 'Built: ' + time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
             'Signature: openpgp-detached']
    lines += ['File: %s %d %s' % (name, len(data), hashlib.sha256(data).hexdigest()) for name, data in payloads]
    return ('\n'.join(lines) + '\n').encode()


def build(out, version, payloads, sign):
    if not VERSION_RE.fullmatch(version): raise SystemExit('bad version %r' % version)
    names = [n for n, _ in payloads]
    if 'kernel.bin' not in names and 'init' not in names: raise SystemExit('a bundle needs a kernel or an init')
    manifest = manifest_text(version, payloads); signature = sign(manifest)
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode='w', format=tarfile.USTAR_FORMAT) as tar:
        for name, data in [('MANIFEST', manifest), ('MANIFEST.sig', signature), *payloads]:
            info = tarfile.TarInfo(name); info.size = len(data); info.mode = 0o644; info.mtime = int(time.time()); info.uname = info.gname = 'root'
            tar.addfile(info, io.BytesIO(data))
    Path(out).write_bytes(buffer.getvalue())
    print('[update] %s: version %s, %s (%d bytes)' % (out, version, ', '.join(names), len(buffer.getvalue())))


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='action', required=True)
    k = sub.add_parser('keygen'); k.add_argument('keydir', type=Path); k.add_argument('--uid', default='NexusOS updates <updates@nexus.invalid>')
    b = sub.add_parser('build'); b.add_argument('out', type=Path); b.add_argument('--version', required=True)
    b.add_argument('--key', type=Path); b.add_argument('--sign-command')
    b.add_argument('--kernel', type=Path, default=OUT / 'kernel.bin'); b.add_argument('--init', type=Path, default=OUT / 'desktop.elf')
    b.add_argument('--loader', type=Path, default=OUT / 'BOOTX64.EFI'); b.add_argument('--no-loader', action='store_true')
    b.add_argument('--kernel-sig', type=Path, help='Secure Boot signature of --kernel (build.py secureboot: out/kernel.sig)')
    b.add_argument('--no-kernel', action='store_true'); b.add_argument('--no-init', action='store_true')
    s = sub.add_parser('show'); s.add_argument('bundle', type=Path)
    rk = sub.add_parser('release-key'); rk.add_argument('--keydir', type=Path); rk.add_argument('--force', action='store_true')
    rk.add_argument('--uid', default='NexusOS release updates <updates@nexusos.invalid>')
    rk.add_argument('--tree-keyring', type=Path, default=TREE_KEYRING, help=argparse.SUPPRESS)   # tests: a scratch copy
    r = sub.add_parser('release'); r.add_argument('out', type=Path)
    pf = sub.add_parser('publish-folder'); st = sub.add_parser('stage'); pre = sub.add_parser('preflight')
    for p in (pf, st, pre):
        p.add_argument('dir', type=Path); p.add_argument('--channel', default='stable')
    for p in (pf, st):
        p.add_argument('--bundle', type=Path, required=p is st, help='an existing signed bundle')
        p.add_argument('--note', action='append', default=[], metavar='TEXT')
        p.add_argument('--notes', type=Path, help='a text file, one note a line')
    pre.add_argument('--keyring', type=Path, default=TREE_KEYRING)
    pf.add_argument('--unsigned-kernel', action='store_true', help=argparse.SUPPRESS)   # tests: a bundle without kernel.sig
    for p in (r, pf, st, pre):
        p.add_argument('--version', help='default: arch/x86_64/RELEASE')
    for p in (r, pf, st):
        p.add_argument('--keydir', type=Path)
        p.add_argument('--tree-keyring', type=Path, default=TREE_KEYRING, help=argparse.SUPPRESS)
    for p in (r, pf):
        p.add_argument('--no-init', action='store_true'); p.add_argument('--no-loader', action='store_true')
    v = sub.add_parser('verify'); v.add_argument('bundle', type=Path); v.add_argument('--keyring', type=Path, default=TREE_KEYRING)
    a = ap.parse_args(argv)
    if a.action == 'release-key':
        keydir = a.keydir or default_keydir(); private = keydir / 'update-key.json'
        if private.exists() and not a.force:
            raise SystemExit('the release key exists already (%s); systems trust its public half: --force replaces it' % private)
        key = pgp().TestKey.generate(a.uid)
        if private.exists():
            backup = private.with_name('update-key.%d.json' % int(time.time())); private.replace(backup); print('[update] old key kept as', backup)
        private_file(private, key.save())
        (keydir / 'nexusos-update.pgp').write_bytes(key.public_packets())
        a.tree_keyring.parent.mkdir(parents=True, exist_ok=True); a.tree_keyring.write_bytes(key.public_packets())
        a.tree_keyring.with_suffix('.fingerprint').write_text(key.fingerprint.hex().upper() + '\n')
        print('[update] release key %s: private %s, public %s (back up %s)' % (key.fingerprint.hex().upper(), private, a.tree_keyring, keydir))
    elif a.action == 'preflight':
        files = preflight(a.dir, a.channel, a.version or release_version(), a.keyring)
        print('[update] verified release:', ', '.join(files))
    elif a.action in ('release', 'publish-folder', 'stage'):
        keydir = a.keydir or default_keydir(); private = keydir / 'update-key.json'
        if not private.is_file(): raise SystemExit('no release key in %s: create it once with `update_bundle.py release-key`' % keydir)
        key = pgp().TestKey.load(private.read_text())
        if not a.tree_keyring.is_file() or openpgp_packets(a.tree_keyring.read_bytes())[0] != (6, key.key_body):
            raise SystemExit('the release key in %s is not the one in %s: systems would refuse the bundle' % (private, a.tree_keyring))
        if a.action in ('publish-folder', 'stage'):
            notes = a.note + (a.notes.read_text(encoding='utf-8').splitlines() if a.notes else [])
            if a.action == 'stage':
                version = a.version or release_version()
                files = stage(a.dir, a.channel, version, a.bundle, notes, key.detach_sign, a.tree_keyring)
                print('[update] staged version %s in %s: %s' % (version, a.dir, ', '.join(files)))
                return 0
            if a.bundle:
                version = verify_bundle(a.bundle, a.tree_keyring, a.unsigned_kernel); bundle = a.bundle
                if a.version and a.version != version: raise SystemExit('%s is version %s, not %s' % (a.bundle, version, a.version))
            else:
                version = a.version or release_version(); bundle = a.dir / ('nexusos-%s.nxu' % re.sub('[^0-9A-Za-z.-]', '.', version))
                if not any(n.strip() for n in notes): raise SystemExit('say what is new: --note "..." (or --notes FILE)')
                if bundle.exists(): raise SystemExit('%s exists: give another --version, or --bundle %s to publish it again' % (bundle, bundle))
                a.dir.mkdir(parents=True, exist_ok=True)
                main(['release', str(bundle), '--version', version, '--keydir', str(keydir), '--tree-keyring', str(a.tree_keyring)] +
                     ['--no-init'] * a.no_init + ['--no-loader'] * a.no_loader)
            files = publish_folder(a.dir, a.channel, version, bundle, notes, key.detach_sign, a.tree_keyring, a.unsigned_kernel)
            print('[update] version %s is ready. Upload these files together, as one release that is marked as the latest:' % version)
            for name in files: print('  ' + str(a.dir / name))
            return 0
        sb = module('nexus_update_sb', HERE / 'uefi/secureboot.py')
        payloads = [('kernel.bin', (OUT / 'kernel.bin').read_bytes())]
        sb.sign(OUT / 'kernel.bin', OUT / 'kernel.sig', sb.DEFAULT_KEYDIR)   # the kernel signature for Secure Boot, made now
        payloads.append(('kernel.sig', (OUT / 'kernel.sig').read_bytes()))
        if not a.no_init: payloads.append(('init', (OUT / 'desktop.elf').read_bytes()))
        if not a.no_loader:
            efi = module('nexus_update_sbefi', HERE / 'uefi/secureboot_efi.py')
            efi.sign_pe(str(OUT / 'BOOTX64.EFI'), str(OUT / 'BOOTX64-signed.EFI')); efi.verify_pe(OUT / 'BOOTX64-signed.EFI', HERE / 'uefi/keys/db.der')
            payloads.append(('BOOTX64.EFI', (OUT / 'BOOTX64-signed.EFI').read_bytes()))
        build(a.out, a.version or release_version(), payloads, key.detach_sign)
        verify_bundle(a.out, a.tree_keyring)
    elif a.action == 'verify':
        (verify_folder if a.bundle.is_dir() else verify_bundle)(a.bundle, a.keyring)
    elif a.action == 'keygen':
        key = pgp().TestKey.generate(a.uid); a.keydir.mkdir(parents=True, exist_ok=True)
        (a.keydir / 'update-key.json').write_text(key.save()); (a.keydir / 'nexusos-update.pgp').write_bytes(key.public_packets())
        print('[update] key %s: %s' % (key.fingerprint.hex().upper(), a.keydir))
    elif a.action == 'build':
        if bool(a.key) == bool(a.sign_command): raise SystemExit('give --key or --sign-command')
        if a.key:
            key = pgp().TestKey.load(a.key.read_text()); sign = key.detach_sign
        else:
            def sign(manifest):
                return subprocess.run(a.sign_command, shell=True, input=manifest, capture_output=True, check=True).stdout
        payloads = []
        for name, path, skip in (('kernel.bin', a.kernel, a.no_kernel), ('init', a.init, a.no_init), ('BOOTX64.EFI', a.loader, a.no_loader)):
            if not skip: payloads.append((name, Path(path).read_bytes()))
        if a.kernel_sig:   # the UEFI loader verifies a slot kernel against the slot's kernel.sig (uefi/abslot.c)
            if a.no_kernel: raise SystemExit('--kernel-sig needs the kernel in the bundle')
            signature = a.kernel_sig.read_bytes()
            if len(signature) != 256: raise SystemExit('kernel.sig must be a 256-byte RSA-2048 signature')
            payloads.append(('kernel.sig', signature))
        build(a.out, a.version, payloads, sign)
    else:
        with tarfile.open(a.bundle) as tar:
            for m in tar.getmembers(): print('%-14s %10d' % (m.name, m.size))
            print(tar.extractfile('MANIFEST').read().decode())
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
