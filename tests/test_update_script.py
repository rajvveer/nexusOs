"""nexus-update (arch/x86_64/services/nexus-update) without a VM: the real script in dash, with its folders in WORK and small
replacements for the programs that need NexusOS or root (wget, setpriv, flock, dpkg, sqv, ...), against a server that lies
(update_server.py). What the replacements cannot show (the real wget and its user, the boot slots) is in test_x64_update.py.

    python -I tests/test_update_script.py [WORK] [--local]      --local: only the bundles given as a file
"""
from pathlib import Path
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
STUB = r'''"""Replacements for programs of the system: stubs.py NAME ARGUMENTS..."""
import http.client, os, re, ssl, sys, urllib.parse
from pathlib import Path
here = Path(__file__).resolve().parent; name, argv = sys.argv[1], sys.argv[2:]
def order(c): return 0 if c == '' or c.isdigit() else ord(c) if c.isalpha() else -1 if c == '~' else ord(c) + 256
def compare(a, b):   # one part of a Debian version
    while a or b:
        x, y = re.match(r'\D*', a).group(), re.match(r'\D*', b).group(); a, b = a[len(x):], b[len(y):]
        for i in range(max(len(x), len(y))):
            p, q = order(x[i:i + 1]), order(y[i:i + 1])
            if p != q: return p - q
        x, y = re.match(r'\d*', a).group(), re.match(r'\d*', b).group(); a, b = a[len(x):], b[len(y):]
        if int(x or 0) != int(y or 0): return int(x or 0) - int(y or 0)
    return 0
if name == 'dpkg':
    split = lambda v: v.rpartition('-')[::2] if '-' in v else (v, '')
    (av, ar), (bv, br) = split(argv[1]), split(argv[3]); assert argv[0] == '--compare-versions' and argv[2] == 'gt'
    sys.exit(0 if (compare(av, bv) or compare(ar, br)) > 0 else 1)
if name == 'sqv':   # --keyring KEYRING SIGNATURE FILE
    sys.path.insert(0, str(here)); from update_server import TOOL
    try: good = TOOL.openpgp_verify(Path(argv[1]).read_bytes(), Path(argv[2]).read_bytes(), Path(argv[3]).read_bytes())
    except Exception: good = False
    if not good: print('No acceptable signatures found', file=sys.stderr)
    sys.exit(0 if good else 1)
# wget as nexus-update calls it: -S to stderr, the body to stdout, --start-pos, no redirects
def note(*a): print(*a, file=sys.stderr, flush=True)
url = argv[-1]; start = next((int(a[12:]) for a in argv if a.startswith('--start-pos=')), 0); u = urllib.parse.urlsplit(url)
if argv[-2] != '--' or '--max-redirect=0' not in argv: sys.exit(2)
context = None
if u.scheme == 'https': context = ssl.create_default_context(cafile=str(here / 'ca.pem'))
try:
    c = (http.client.HTTPSConnection(u.hostname, u.port, timeout=30, context=context) if context else http.client.HTTPConnection(u.hostname, u.port, timeout=30))
    http.client._MAXHEADERS = 10 ** 9
    c.request('GET', u.path or '/', headers={'Range': 'bytes=%d-' % start} if start else {}); r = c.getresponse()
except ssl.SSLCertVerificationError as e: note('ERROR: cannot verify the certificate'); sys.exit(5)
except (OSError, http.client.HTTPException) as e: note('wget: unable to connect'); sys.exit(4)
note('  HTTP/1.1 %d %s' % (r.status, r.reason))
for k, v in r.getheaders(): note('  %s: %s' % (k, v))
if r.status in (301, 302, 303, 307, 308): note('0 redirections exceeded.'); sys.exit(8)
if r.status == 416: sys.exit(0)
if r.status not in (200, 206): note('ERROR %d' % r.status); sys.exit(8)
skip = start if r.status == 200 else 0; left = r.length
try:
    while True:
        data = r.read1(65536)
        if not data: break
        if left is not None: left -= len(data)
        drop = min(skip, len(data)); skip -= drop; os.write(1, data[drop:])
except OSError as e: sys.exit(3 if e.errno == 32 or e.errno == 22 else 4)
sys.exit(4 if left else 0)
'''


def sh_path(path):
    """D:\\x -> /d/x: GNU tar takes D: for a host name."""
    text = Path(path).resolve().as_posix()
    return '/' + text[0].lower() + text[2:] if re.match('[A-Za-z]:/', text) else text


class System:
    """One installation: its folders under WORK/NAME and the script with its paths changed to them."""
    def __init__(self, work, name, release):
        self.dir = work / name; self.dir.mkdir(parents=True); self.release = release; self.free = 1 << 20; self.magic = 'ef53'
        for d in ('bin', 'boot', 'state', 'firmware'): (self.dir / d).mkdir()
        (self.dir / 'state').rmdir(); (self.dir / 'release').write_bytes((release + '\n').encode()); self.cmdline('quiet')
        text = (ROOT / 'arch/x86_64/services/nexus-update').read_text(encoding='utf-8')
        base = sh_path(self.dir)
        for line, value in (('CONF=/etc/nexus/update.conf', 'CONF=%s/conf' % base), ('BOOT=/boot/nexus', 'BOOT=%s/boot/nexus' % base), ('STATE=/var/lib/nexus/update', 'STATE=%s/state' % base),
                            ('RELEASE=/usr/lib/nexus/release', 'RELEASE=%s/release' % base), ('CMDLINE=/proc/cmdline', 'CMDLINE=%s/cmdline' % base), ('FIRMWARE=/sys/firmware/efi', 'FIRMWARE=%s/firmware' % base),
                            ('export LC_ALL=C PATH=/usr/sbin:/usr/bin:/sbin:/bin', 'export LC_ALL=C PATH=%s/bin:/usr/bin:/bin' % base)):
            if text.count('\n' + line + '\n') != 1: raise SystemExit('nexus-update has no line %r any more' % line)
            text = text.replace('\n' + line + '\n', '\n' + value + '\n')
        (self.dir / 'nexus-update').write_bytes(text.encode('utf-8'))
        stubs = self.dir / 'bin/stubs.py'; stubs.write_text(STUB, encoding='utf-8'); python = '"%s" -I %s/bin/stubs.py' % (sh_path(sys.executable), base)
        shutil.copy(ROOT / 'tests/update_server.py', self.dir / 'bin/update_server.py')   # sqv: the tree's verifier
        (self.dir / 'bin/update_server.py').write_text((ROOT / 'tests/update_server.py').read_text(encoding='utf-8').replace('ROOT = Path(__file__).resolve().parents[1]', 'ROOT = Path(%r)' % str(ROOT)), encoding='utf-8')
        for name, body in {
                'id': 'case "$*" in -u) echo 0 ;; "-u _apt") echo 42 ;; *) exit 1 ;; esac',
                'stat': 'case "$*" in "-f -c %%t /") cat %s/magic ;; "-f -c %%T /") echo vfat ;; "-f -c %%a %%S "*) cat %s/free ;; "-c %%d "*) echo 1 ;; *) exec /usr/bin/stat "$@" ;; esac' % (base, base),
                'flock': 'exec perl -e \'use Fcntl ":flock"; open(F, ">&=", $ARGV[2]) or exit 70; my $end = time + $ARGV[1]; until (flock(F, LOCK_EX | LOCK_NB)) { exit 1 if time >= $end; select(undef, undef, undef, 0.2) }\' -- "$@"',
                'setpriv': 'echo "$*" >> %s/setpriv.log; while [ "$1" != wget ]; do shift; done; exec "$@"' % base,
                'logger': 'echo "$*" >> %s/log' % base, 'dbus-send': 'echo "$*" >> %s/dbus.log' % base, 'sync': 'exit 0',
                'wget': 'exec %s wget "$@"' % python, 'dpkg': 'exec %s dpkg "$@"' % python, 'sqv': '[ ! -f %s/hook ] || . %s/hook\nexec %s sqv "$@"' % (base, base, python)}.items():
            f = self.dir / 'bin' / name; f.write_bytes(('#!/bin/sh\n' + body + '\n').encode()); f.chmod(0o755)

    def cmdline(self, text): (self.dir / 'cmdline').write_bytes((text + '\n').encode())
    def conf(self, source, **settings):
        lines = ['SOURCE=%s' % source, 'VERIFY_COMMAND="sqv --keyring %s"' % sh_path(self.dir.parent / 'keys/nexusos-update.pgp')] + ['%s=%s' % kv for kv in settings.items()]
        (self.dir / 'conf').write_bytes(('\n'.join(lines) + '\n').encode())
    def start(self, *argv):
        (self.dir / 'free').write_bytes(b'%d 4096\n' % self.free); (self.dir / 'magic').write_bytes(self.magic.encode() + b'\n')
        line = 'exec %s %s/nexus-update --status-fd 3 %s 3> %s/progress' % (SHELL, sh_path(self.dir), ' '.join(argv), sh_path(self.dir))
        return subprocess.Popen([shutil.which('sh'), '-c', line], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, cwd=self.dir)
    def run(self, *argv):
        p = self.start(*argv); self.out = p.communicate(timeout=300)[0].decode('utf-8', 'replace').replace('\r', ''); return p.returncode
    def state(self):
        path = self.dir / 'state/state'; fields = {}
        for line in path.read_text(encoding='utf-8').splitlines() if path.is_file() else []: k, _, v = line.partition(': '); fields.setdefault(k, v)
        return fields
    def file(self, name): p = self.dir / name; return p.read_text(errors='replace').strip() if p.is_file() else ''
    def has(self, name): return (self.dir / 'state/download' / name).is_file()
    def progress(self): return (self.dir / 'progress').read_text(errors='replace').splitlines()


SHELL = 'dash' if shutil.which('dash') else 'sh'
RESULTS = []


def check(name, ok, detail=''):
    RESULTS.append({'check': name, 'ok': bool(ok)})
    print('%s %s%s' % ('PASS' if ok else 'FAIL', name, '' if ok else '  (%s)' % str(detail)[:900]), flush=True); return ok


def local_bundles(work, system, build, key, running, new, payloads, manifest):
    """`apply FILE`: the file and what is in it come from somebody who does not have the signing key."""
    def packed(name, members):   # a bundle of exactly these members: (name, bytes), or a TarInfo without content
        path = work / name
        with tarfile.open(path, 'w', format=tarfile.USTAR_FORMAT) as tar:
            for member in members:
                if isinstance(member, tarfile.TarInfo): tar.addfile(member); continue
                info = tarfile.TarInfo(member[0]); info.size = len(member[1]); info.mode = 0o644; tar.addfile(info, io.BytesIO(member[1]))
        return path
    def entry(name, kind, target=''): info = tarfile.TarInfo(name); info.type = kind; info.linkname = target; info.mode = 0o755; return info
    def refused(name, members, why, *argv):
        path = packed('refused.nxu', members); code = s.run('apply', sh_path(path), *argv)
        check('local bundle, %s: refused, nothing installed' % name, code == 1 and why in s.out and not (s.dir / 'boot/nexus/bootctl').exists() and not (s.dir / 'boot/nexus/slot-b').exists() and not list((s.dir / 'state').glob('apply.*')), (code, s.out))
    s = system(); s.conf('https://127.0.0.1:1')
    signed = [('MANIFEST', manifest[0]), ('MANIFEST.sig', manifest[1])]; good = signed + payloads; target = (work / 'target'); target.write_bytes(payloads[1][1]); at = sh_path(target)
    plain = 'something other than regular files'
    refused('init is a symbolic link', signed + [payloads[0], entry('init', tarfile.SYMTYPE, at)], plain)
    refused('a link, then a file of the same name', signed + [payloads[0], entry('init', tarfile.SYMTYPE, at), payloads[1]], plain)
    refused('MANIFEST is a symbolic link', [entry('MANIFEST', tarfile.SYMTYPE, at)] + good[1:], plain)
    refused('init is a hard link', good + [entry('init', tarfile.LNKTYPE, 'kernel.bin')], plain)
    refused('init is a folder', signed + [payloads[0], entry('init', tarfile.DIRTYPE)], plain)
    refused('init is a device', signed + [payloads[0], entry('init', tarfile.CHRTYPE)], plain)
    refused('a second init', good + [('init', b'other')], 'duplicate member')
    refused('a name with a path', good + [('../init', b'other')], 'unexpected member')
    refused('no signature', good[:1] + payloads, 'no MANIFEST/MANIFEST.sig')
    refused('an endless MANIFEST', [('MANIFEST', manifest[0] + b'#' * 70000)] + good[1:], 'too large')
    old_payloads = [('kernel.bin', os.urandom(3000)), ('init', os.urandom(2000))]; older = '0.' + running; build(work / 'old.nxu', older, old_payloads, key.detach_sign)
    with tarfile.open(work / 'old.nxu') as tar: old_signed = [(n, tar.extractfile(n).read()) for n in ('MANIFEST', 'MANIFEST.sig')]
    refused('an older one with a good signature', old_signed + old_payloads, 'not newer')
    refused('the old signed MANIFEST with other files', old_signed + payloads, 'does not match its signed manifest', '--allow-downgrade')
    refused('both signed MANIFESTs', signed + old_signed + payloads, 'duplicate member')
    # The file is exchanged while its signature is checked (the hook runs in place of sqv): what was checked is installed.
    path = packed('exchanged.nxu', good); other = packed('other.nxu', signed + [(n, bytes(len(d))) for n, d in payloads])
    (s.dir / 'hook').write_bytes(('cp %s %s\n' % (sh_path(other), sh_path(path))).encode()); code = s.run('apply', sh_path(path)); slot = s.dir / 'boot/nexus/slot-b'
    check('a bundle exchanged after its check: the checked one is installed', code == 0 and path.read_bytes() == other.read_bytes() and all((slot / n).read_bytes() == d for n, d in payloads) and s.file('boot/nexus/slot-b/VERSION') == new, (code, s.out))


def main():
    import update_server as us
    argv = [a for a in sys.argv[1:] if a != '--local']
    work = Path(argv[0] if argv else ROOT / 'arch/x86_64/out/test-update-script').resolve() / ('run-%d' % int(time.time())); work.mkdir(parents=True)
    pgp = us.load('update_script_pgp', ROOT / 'tests/pgp_sign.py'); key, other = pgp.TestKey.generate('Test <a@test.invalid>'), pgp.TestKey.generate('Other <b@test.invalid>')
    (work / 'keys').mkdir(); (work / 'keys/nexusos-update.pgp').write_bytes(key.public_packets())
    running = us.TOOL.release_version(); new = running + '.2'; nxu = work / 'new.nxu'
    payloads = [('kernel.bin', os.urandom(400000)), ('init', os.urandom(300000))]
    us.TOOL.build(nxu, new, payloads, key.detach_sign); bundle = nxu.read_bytes(); us.TOOL.build(work / 'foreign.nxu', new, payloads, other.detach_sign)
    with tarfile.open(nxu) as tar: manifest = tuple(tar.extractfile(n).read() for n in ('MANIFEST', 'MANIFEST.sig'))
    cases = us.cases(key, other, running, new, bundle, (work / 'foreign.nxu').read_bytes(), manifest); name = 'nexusos-%s.nxu' % new
    server = us.UpdateServer(cases); ca, tls = us.test_authority(work / 'tls'); secure = us.UpdateServer({}, tls)
    plain = 'http://127.0.0.1:%d/' % server.port; https = 'https://127.0.0.1:%d/' % secure.port
    secure.cases.update({**cases, 'down': (cases['good'][0], us.redirect(lambda h, n: plain + 'good/' + n)), 'downbundle': (cases['good'][0], us.redirect(lambda h, n: plain + 'good/' + n, ['.nxu'])),
                         'moved': (cases['good'][0], us.redirect(lambda h, n: https + 'good/' + n))})
    count = 0

    def system():
        nonlocal count; count += 1; s = System(work, 'system%d' % count, running); (s.dir / 'bin/ca.pem').write_text(ca); return s
    try:
        local_bundles(work, system, us.TOOL.build, key, running, new, payloads, manifest)
        if '--local' in sys.argv: return result(work)
        # ---- installations that cannot take updates
        s = system(); s.conf(plain + 'good'); (s.dir / 'firmware').rmdir()
        check('a computer without UEFI: exit 4 and the reason', s.run('check') == 4 and 'UEFI' in s.out and s.state().get('Status') == 'unsupported' and 'UEFI' in s.state().get('Reason', ''), s.out)
        check('without UEFI nothing is asked', not server.requests, server.requests)
        check('without UEFI the timer is quiet', s.run('auto') == 0 and not s.out.strip(), s.out)
        s.cmdline('quiet nexus.slot=a'); check('booted from a slot: fine without /sys/firmware/efi', s.run('check') == 0, s.out)
        s = system(); s.conf(plain + 'good'); s.magic = '4d44'
        check('a FAT32 root: exit 4 and the reason', s.run('upgrade') == 4 and 'ext4' in s.out, s.out)
        check('a FAT32 root: apply too', s.run('apply', sh_path(nxu)) == 4 and 'ext4' in s.out and not (s.dir / 'boot/nexus').exists(), s.out)
        # ---- no server
        s = system(); s.conf('http://127.0.0.1:%d' % us.free_port())
        check('offline: exit 5', s.run('check') == 5 and 'no connection' in s.out and 'no connection' in s.state().get('Error', ''), s.out)
        check('offline: the timer is quiet and leaves no error', s.run('auto') == 0 and not s.out.strip() and 'Error' not in s.state() and 'Activity' not in s.state(), (s.out, s.state()))
        s.conf(plain + 'nowhere'); check('no index on the server: exit 5', s.run('check') == 5 and 'no update information' in s.out, s.out)
        s.conf(plain + 'error'); check('a server error: exit 5', s.run('check') == 5 and 'HTTP 503' in s.out, s.out)
        for bad in ('file:///etc', 'ftp://127.0.0.1', "'https://a b/c'", "'https://x/;id'$(printf \\\\nq)", 'https://user@host/x'):
            s.conf(bad); before = len(server.requests); check('SOURCE=%s is refused' % bad, s.run('check') == 1 and 'not an https address' in s.out and len(server.requests) == before, s.out)
        # ---- an index nobody may trust
        s = system()
        for case in ('badsig', 'edited', 'manifest', 'channel', 'path', 'endless', 'headers', 'file', 'ftp', 'circle', 'option', 'userinfo'):
            s.conf(plain + case); code = s.run('check')
            check('index %s: refused, nothing kept' % case, code in ((5, 6, 1) if case == 'headers' else (6,)) and not (s.dir / 'state/index').exists() and not (s.dir / 'state/seen-stable').exists() and s.state().get('Status') == 'none' and s.state().get('Error', '').startswith(str(code)), (code, s.out, s.state()))
        s.conf(plain + 'nosig'); check('index without a signature: not used', s.run('check') == 5 and s.state().get('Status') == 'none', s.out)
        check('the download log stays small', (s.dir / 'state/download/log').stat().st_size <= 262144)
        s.conf(plain + 'swap'); check('a release that is just being replaced: asked again', s.run('check') == 0, s.out)
        s = system(); s.conf(plain + 'lost'); check('a lost connection: asked again', s.run('download') == 0 and s.state().get('Status') == 'ready' and 'trying again' in s.out, s.out)
        # ---- a good one
        s = system(); s.conf(plain + 'good/'); code = s.run('check'); st = s.state()
        check('check: exit 0 and the version', code == 0 and 'version %s is available' % new in s.out and st.get('Status') == 'available' and st.get('Version') == new and st.get('Running') == running and st.get('Notes') == 'Test release %s.' % new, (s.out, st))
        check('check fetches no bundle', not server.asked('good', name)); check('notes are only text', not (s.dir / 'owned').exists() and '$(touch owned)' in s.file('state/state'))
        check('wget runs as _apt without capabilities', re.match(r'--reuid _apt --regid 65534 --clear-groups --no-new-privs --inh-caps=-all --bounding-set=-all wget ', s.file('setpriv.log')), s.file('setpriv.log')[:300])
        s.conf(plain + 'replay'); check('an index older than the known one: refused', s.run('check') == 6 and 'old information' in s.out and s.file('state/seen-stable') == us.DAY2 and s.state().get('Version') == new, (s.out, s.state()))
        s.conf(plain + 'same'); check('the running version: exit 3', s.run('check') == 3 and 'up to date' in s.out and s.state().get('Status') == 'current', s.out)
        s.conf(plain + 'older'); check('an older version: exit 3', s.run('download') == 3 and s.state().get('Status') == 'current' and not s.has('bundle.nxu'), s.out)
        s.conf(plain + 'good'); check('and after it the previous index is a replay', s.run('check') == 6, s.out)
        # ---- bundles
        for case, why in (('changed', 'SHA-256'), ('short', 'shorter'), ('long', 'larger'), ('mixed', 'not a valid NexusOS bundle'), ('foreign', 'not a valid NexusOS bundle')):
            s = system(); s.conf(plain + case); code = s.run('download')
            check('bundle %s: refused, nothing kept' % case, code == 6 and why in s.out and not s.has('bundle.nxu') and not s.has('bundle.part') and s.state().get('Status') == 'available' and s.state().get('Error', '').startswith('6 '), (code, s.out, s.state()))
        s = system(); s.conf(plain + 'damaged'); check('bundle damaged: nothing installed', s.run('upgrade') == 1 and 'does not match its signed manifest' in s.out and not (s.dir / 'boot/nexus/bootctl').exists() and not (s.dir / 'boot/nexus/slot-b').exists(), s.out)
        s = system(); s.conf(plain + 'missing'); check('bundle missing: exit 5', s.run('download') == 5 and 'HTTP 404' in s.out, s.out)
        s = system(); s.conf(plain + 'good'); s.free = 16800; before = len(server.asked('good', name))
        check('no space: exit 7 before anything is fetched', s.run('download') == 7 and 'free space' in s.out and len(server.asked('good', name)) == before, s.out)
        s.free = 1 << 20; code = s.run('download'); st = s.state(); lines = s.progress()
        check('download: fetched, verified, ready', code == 0 and st.get('Status') == 'ready' and (s.dir / 'state/download/bundle.nxu').read_bytes() == bundle and not s.has('bundle.part') and 'Error' not in st, (code, s.out, st))
        check('progress lines', any(l.startswith('dlstatus:1:') and 'Downloading NexusOS ' + new in l for l in lines) and lines[-1].startswith('pmstatus:nexusos:100:'), lines)
        before = len(server.asked('good', name)); check('downloaded already: not fetched again', s.run('download') == 0 and len(server.asked('good', name)) == before, s.out)
        s = system(); s.conf(plain + 'moved'); check('ordinary redirects are followed', s.run('download') == 0 and s.has('bundle.nxu'), s.out)
        # ---- broken connections
        s = system(); s.conf(plain + 'cut'); code = s.run('download'); starts = [r[2] for r in server.asked('cut', name)]
        check('broken connections are resumed', code == 0 and s.has('bundle.nxu') and len(starts) >= 3 and starts[0] == 0 and starts == sorted(starts) and starts[-1] > 0, (code, starts, s.out))
        s = system(); s.conf(plain + 'norange'); check('a server without ranges: whole again, the known bytes skipped', s.run('download') == 0 and s.has('bundle.nxu'), s.out)
        s = system(); s.conf(plain + 'breaks'); code = s.run('download'); kept = (s.dir / 'state/download/bundle.part').stat().st_size if s.has('bundle.part') else 0
        check('the server dies: exit 5, the part is kept', code == 5 and kept == len(bundle) // 2 and 'continues' in s.out, (code, kept, s.out))
        s.conf(plain + 'good'); before = len(server.asked('good', name)); code = s.run('download'); starts = [r[2] for r in server.asked('good', name)[before:]]
        check('the next run goes on where it stopped', code == 0 and starts == [kept] and s.state().get('Status') == 'ready', (code, starts, s.out))
        s = system(); server.requests.clear(); s.conf(plain + 'breaks'); s.run('download'); part = s.dir / 'state/download/bundle.part'; part.write_bytes(bytes(part.stat().st_size))
        s.conf(plain + 'good'); code = s.run('download'); starts = [r[2] for r in server.asked('good', name)]
        check('a part damaged by a power cut: fetched again as a whole', code == 0 and len(starts) == 2 and starts[1] == 0 and s.has('bundle.nxu'), (code, starts, s.out))
        # ---- https
        s = system(); s.conf(https + 'good'); check('https with a known certificate', s.run('download') == 0 and s.has('bundle.nxu'), s.out)
        s = system(); s.conf(https + 'moved'); check('https to https is followed', s.run('check') == 0, s.out)
        s.conf(https + 'down'); check('https to plain http: refused', s.run('check') == 6 and 'not https' in s.out, s.out)
        s = system(); s.conf(https + 'downbundle'); check('https to plain http for the bundle: refused', s.run('download') == 6 and 'not https' in s.out and not s.has('bundle.nxu') and not s.file('state/download/bundle.part'), s.out)
        (s.dir / 'bin/ca.pem').write_text(us.test_authority(work / 'tls2')[0]); s.conf(https + 'good'); check('https with an unknown certificate: exit 5', s.run('check') == 5 and 'certificate' in s.out, s.out)
        # ---- install, boot, roll back
        s = system(); s.conf(plain + 'good'); code = s.run('upgrade'); ctl = s.file('boot/nexus/bootctl'); nonce = re.search('nonce=(.*)', ctl).group(1) if ctl else ''
        check('upgrade: fetched and installed into slot b, on trial', code == 0 and 'trial=b' in ctl and 'default=a' in ctl and s.file('boot/nexus/slot-b/VERSION') == new and s.state().get('Status') == 'installed' and s.state().get('Version') == new, (s.out, ctl, s.state()))
        check('upgrade leaves no copy of the bundle', not s.has('bundle.nxu') and not list((s.dir / 'state').glob('apply.*'))); check('no restart without --restart', not s.file('dbus.log'))
        check('installed already: --restart only restarts', s.run('upgrade', '--restart') == 0 and 'installed already' in s.out and 'Manager.Reboot' in s.file('dbus.log'), s.out)
        before = len(server.requests); check('the timer does nothing while an update waits for the restart', s.run('auto') == 0 and len(server.requests) == before)
        s.cmdline('quiet nexus.slot=b nexus.trial=%s nexus.try=1' % nonce); s.run('boot-check'); st = s.state()
        check('it booted: default, version and state', 'default=b' in s.file('boot/nexus/bootctl') and st.get('Running') == new and st.get('Status') == 'current' and st.get('Last', '').startswith('updated %s slot=b' % new), (s.out, st))
        s.cmdline('quiet nexus.slot=b'); check('status after it', s.run('status') == 0 and 'Version:       ' + new in s.out and 'Offered:       nothing newer' in s.out, s.out)
        check('the same bundle again: not newer', s.run('apply', sh_path(nxu)) == 1 and 'not newer' in s.out, s.out)
        s = system(); s.conf(plain + 'good'); s.run('upgrade'); s.cmdline('quiet nexus.slot=a nexus.rollback=b'); s.run('boot-check'); st = s.state()
        check('it did not start: rolled back', st.get('Status') == 'rolled-back' and st.get('Version') == new and st.get('Running') == running and st.get('Last', '').startswith('rolled-back ' + new) and s.file('state/failed') == new, (s.out, st))
        (s.dir / 'state/checked').unlink(); check('the timer does not fetch a version that failed', s.run('auto') == 0 and s.state().get('Status') == 'rolled-back' and not s.has('bundle.nxu'), (s.out, s.state()))
        check('the user can fetch it once more', s.run('download') == 0 and s.state().get('Status') == 'ready', s.out)
        s = system(); s.conf(plain + 'good'); s.run('download'); (s.dir / 'state/download/bundle.nxu').write_bytes(bytes(len(bundle)))
        check('a downloaded bundle damaged by a power cut: fetched again, installed', s.run('upgrade') == 0 and s.state().get('Status') == 'installed', s.out)
        s = system(); s.conf('http://127.0.0.1:%d' % us.free_port()); check('no bundle and no server: nothing installed', s.run('upgrade') == 5 and not (s.dir / 'boot/nexus/bootctl').exists(), s.out)
        check('a local bundle still works', s.run('apply', sh_path(nxu)) == 0 and s.state().get('Status') == 'installed', s.out)
        check('cancel', s.run('cancel') == 0 and 'trial=none' in s.file('boot/nexus/bootctl') and s.state().get('Status') == 'none', (s.out, s.state()))
        # ---- the timer
        s = system(); before = len(server.requests); s.conf(plain + 'good', AUTO='off'); check('AUTO=off asks nobody', s.run('auto') == 0 and len(server.requests) == before and not s.out.strip(), s.out)
        s.conf(plain + 'good', AUTO='check'); check('AUTO=check only tells', s.run('auto') == 0 and s.state().get('Status') == 'available' and not s.has('bundle.nxu'), (s.out, s.state()))
        before = len(server.requests); s.run('auto'); check('one answer a day is enough', len(server.requests) == before)
        s.conf(plain + 'breaks'); server.requests.clear(); s.run('auto'); s.conf(plain + 'good'); s.run('auto')
        check('AUTO=download: an interrupted download goes on the same day', s.state().get('Status') == 'ready', (s.out, s.state())); before = len(server.requests); s.run('auto'); check('ready: nothing more to ask today', len(server.requests) == before)
        s = system(); s.conf(plain + 'badsig'); check('the timer reports a forged index', s.run('auto') == 6 and 'not signed by NexusOS' in s.out, s.out)
        # ---- one run at a time
        s = system(); held = us.threading.Event()
        def slow(h, n, d, start, nth):
            if n.endswith('.nxu'): held.wait(30)
            return False
        server.cases['slow'] = (cases['good'][0], slow); s.conf(plain + 'slow'); first = s.start('download')
        us.wait_for(lambda: s.state().get('Activity', '').startswith('downloading'), 60); st = s.state()
        check('a second run: exit 8', s.run('check') == 8 and 'another update run' in s.out, s.out); check('the state names the running download', st.get('Activity', '').startswith('downloading') and st.get('Pid', '').isdigit(), st)
        held.set(); first.communicate(timeout=120); check('the first run finishes', first.returncode == 0 and s.state().get('Status') == 'ready', s.state())
    finally:
        server.close(); secure.close()
    return result(work)


def result(work):
    passed = all(r['ok'] for r in RESULTS); (work / 'result.json').write_text(json.dumps({'passed': passed, 'checks': RESULTS}, indent=1))
    if passed: shutil.rmtree(work, ignore_errors=True)
    print('RESULT', 'PASS' if passed else 'FAIL', '%d checks' % len(RESULTS), '' if passed else work)
    return 0 if passed else 1


if __name__ == '__main__': sys.exit(main())
