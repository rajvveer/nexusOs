"""Offline release exercise. Run python -I tests/test_update_feed.py WORK [--package-only].
The updater runs under the host harness from test_update_script.py. Only the loopback
server sees the staged files. Slot outcomes are simulated, as in the other host checks.
"""
from pathlib import Path
import argparse
import struct
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import update_server as us
from test_update_script import System, check, result, sh_path

tool = us.TOOL


def refused(label, why, fn, *args):
    try: fn(*args)
    except SystemExit as e: check(label, why in str(e), e)
    else: check(label, False, 'accepted')


def signed_fixture(work):
    # A compressed test header and data for the host checks only. The guest exercises a bootable image.
    z = us.load('feed_image', tool.HERE / 'zimage.py')
    stub = struct.pack('<QII', z.MAGIC, 2, z.V2.size).ljust(z.V2.size, b' ') + b'NXCMDLN1' + bytes(z.CMDLINE_MAX)
    flat = struct.pack('<QIIQQQQ', z.MAGIC, 1, z.V1_SIZE, z.LOAD, z.LOAD + 64, z.LOAD + 65536, 4096) + bytes(8192)
    image = z.pack(stub, flat)[0]
    sb = us.load('feed_sb', tool.HERE / 'uefi/secureboot.py')
    sb.TREE_KEYS = work / 'keys'
    private, cert = sb._self_signed('Disposable feed test')
    sb._write_cert('kernel', cert)
    tool.KERNEL_CERT = sb.TREE_KEYS / 'kernel.der'
    with tempfile.TemporaryDirectory(dir=work) as private_dir:
        sb._write_key(Path(private_dir), 'kernel', private)
        (work / 'kernel.bin').write_bytes(image)
        sb.sign(work / 'kernel.bin', work / 'kernel.sig', private_dir)
        (work / 'invalid.bin').write_bytes(b'not a bootable kernel')
        sb.sign(work / 'invalid.bin', work / 'invalid.sig', private_dir)
    return [('kernel.bin', image), ('kernel.sig', (work / 'kernel.sig').read_bytes())]


def package(work, key, keyring, version, init):
    bundle, folder = work / 'input.nxu', work / 'feed'
    kernel = signed_fixture(work)
    tool.build(bundle, version, kernel + [('init', init)], key.detach_sign)
    args = (folder, 'stable', version, bundle, ['Test upgrade'], key.detach_sign, keyring)
    with tempfile.TemporaryDirectory(dir=work) as private_dir:
        tool.private_file(Path(private_dir) / 'update-key.json', key.save())
        check('stage signed bundle using test keys', tool.main(['stage', str(folder), '--version', version, '--bundle', str(bundle),
              '--note', 'Test upgrade', '--keydir', private_dir, '--tree-keyring', str(keyring)]) == 0)
    files = tool.release_files('stable', version) + ['SHA256SUMS']
    check('release has only four upload files', len(files) == 4 and sorted(files) == sorted(p.name for p in folder.iterdir()))
    verify = ['preflight', str(folder), '--version', version, '--keyring', str(keyring)]
    check('public preflight accepts signed release', tool.main(verify) == 0)
    refused('existing release is preserved', 'exists', tool.stage, *args)
    refused('wrong channel', 'exactly', tool.main, verify + ['--channel', 'beta'])
    # Different versions can map to the same file name at the release host.
    refused('wrong version, same upload name', 'wrong release', tool.main, verify + ['--version', version.replace('+', '.')])
    extra = folder / 'unrelated.txt'; extra.write_bytes(b'unrelated')
    refused('stray file', 'exactly', tool.main, verify)
    extra.unlink()
    for name, reason in [('SHA256SUMS', 'does not match'), (us.INDEX, 'signature'), (files[0], 'does not match')]:
        path = folder / name; saved = path.read_bytes(); path.write_bytes(saved + b'x')
        refused('changed ' + name, reason, tool.main, verify)
        path.write_bytes(saved)
    index = (folder / us.INDEX).read_bytes()
    refused('client download limit', 'bad Bundle', tool.read_index,
            index.replace(b' %d ' % bundle.stat().st_size, b' %d ' % (tool.BUNDLE_LIMIT + 1)))
    refused('extra field in bundle line', 'bad Bundle', tool.read_index, index.replace(b'Bundle: ', b'Bundle: extra '))
    bad = work / 'bad'
    refused('staging mismatched bundle', 'the bundle is', tool.stage, bad, 'stable', version + '.1', *args[3:])
    empty = work / 'empty.nxu'; tool.build(empty, version, [('init', b'')], key.detach_sign)
    refused('empty payload', 'File line', tool.stage, bad, 'stable', version, empty, *args[4:])
    no_kernel = work / 'no-kernel.nxu'; tool.build(no_kernel, version, [('init', init)], key.detach_sign)
    refused('init-only trial would roll back', 'needs a kernel', tool.stage, bad, 'stable', version, no_kernel, *args[4:])
    unsigned = work / 'unsigned.nxu'; tool.build(unsigned, version, kernel[:1], key.detach_sign)
    refused('missing Secure Boot signature', 'no Secure Boot signature', tool.stage, bad, 'stable', version, unsigned, *args[4:])
    invalid = work / 'invalid.nxu'
    invalid_kernel = [('kernel.' + ext, (work / ('invalid.' + ext)).read_bytes()) for ext in ('bin', 'sig')]
    tool.build(invalid, version, invalid_kernel, key.detach_sign)
    refused('signed but unusable trial image', 'unusable trial kernel', tool.stage, bad, 'stable', version, invalid, *args[4:])
    tool.build(invalid, version, [kernel[0], invalid_kernel[1]], key.detach_sign)
    refused('kernel signature from another build', 'kernel.sig does not verify', tool.stage, bad, 'stable', version, invalid, *args[4:])
    tool.build(invalid, version, kernel + [('BOOTX64.EFI', bytes((8 << 20) + 1))], key.detach_sign)
    refused('slot loader beyond firmware read limit', 'slot loader exceeds', tool.stage, bad, 'stable', version, invalid, *args[4:])
    check('failed staging leaves no output', not bad.exists() and not list(work.glob('.nexus-stage-*')))
    return {f: (folder / f).read_bytes() for f in files}


def client(work, running, version, init, files):
    ca, tls = us.test_authority(work / 'tls')
    server = us.UpdateServer({'release': (files, None)}, tls)
    try:
        s = System(work, 'client', running); (s.dir / 'bin/ca.pem').write_text(ca)
        script = s.dir / 'nexus-update'
        script.write_bytes(script.read_bytes().replace(b'KERNEL_CERT=/usr/share/nexus/secureboot/kernel.crt',
                           ('KERNEL_CERT=' + sh_path(work / 'keys/kernel.crt')).encode()))
        s.cmdline('quiet nexus.secureboot=1')
        s.conf('https://127.0.0.1:%d/release' % server.port)
        code = s.run('auto'); st = s.state()
        check('automatic download shows notes and waits for approval', code == 0 and st.get('Status') == 'ready' and
              st.get('Notes') == 'Test upgrade' and st.get('Version') == version and not s.file('boot/nexus/bootctl'), (s.out, st))
        before = len(server.requests)
        code = s.run('upgrade'); ctl = s.file('boot/nexus/bootctl')
        check('offline install of staged bytes into trial slot', code == 0 and len(server.requests) == before and
              'default=a' in ctl and 'trial=b' in ctl and (s.dir / 'boot/nexus/slot-b/init').read_bytes() == init, (s.out, ctl))
        slot = s.dir / 'boot/nexus/slot-b'
        check('installed kernel and Secure Boot signature match the release',
              all((slot / f).is_file() and (slot / f).read_bytes() == (work / f).read_bytes() for f in ('kernel.bin', 'kernel.sig')))
        s.cmdline('quiet nexus.secureboot=1 nexus.slot=a nexus.rollback=b'); code = s.run('boot-check')
        check('failed trial restores prior release', code == 0 and s.state().get('Status') == 'rolled-back' and
              s.state().get('Running') == running and s.file('state/failed') == version, (s.out, s.state()))
        (s.dir / 'state/checked').unlink(missing_ok=True); before = len(server.requests); code = s.run('auto')
        seen = [name for _, name, *_ in server.requests[before:]]
        check('next timer checks index and skips failed version', code == 0 and us.INDEX in seen and
              not any(name.endswith('.nxu') for name in seen) and not s.has('bundle.nxu'), (s.out, seen))
        code = s.run('upgrade'); ctl = s.file('boot/nexus/bootctl')
        nonce = next((line[6:] for line in ctl.splitlines() if line.startswith('nonce=')), '')
        check('explicit retry starts another trial', code == 0 and 'trial=b' in ctl and nonce, (s.out, ctl))
        s.cmdline('quiet nexus.slot=b nexus.trial=%s nexus.try=1' % nonce); code = s.run('boot-check')
        check('successful boot makes the trial permanent', code == 0 and 'default=b' in s.file('boot/nexus/bootctl') and
              not s.file('state/failed') and s.state().get('Running') == version and s.state().get('Status') == 'current', (s.out, s.state()))
    finally:
        server.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('work', type=Path); ap.add_argument('--package-only', action='store_true')
    args = ap.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(dir=args.work.resolve(), prefix='feed-'))
    key = tool.pgp().TestKey.generate('Feed test <qa@test.invalid>')
    keyring = work / 'keys/nexusos-update.pgp'; keyring.parent.mkdir(); keyring.write_bytes(key.public_packets())
    running = tool.release_version(); version = running + '+2'; init = b'init fixture' * 1000
    files = package(work, key, keyring, version, init)
    if not args.package_only: client(work, running, version, init, files)
    return result(work)


if __name__ == '__main__': sys.exit(main())
