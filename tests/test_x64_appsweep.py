"""Application compatibility sweep on an installed Debian 13 ext4 root (app3b, wave 3b).

    python -I tests/test_x64_appsweep.py WORK --base INSTALLED.qcow2 [--batches desktop,graphics,media,dev,formats,steam|all]
           [--quick] [--apps a,b] [--apt-cache DIR] [--artifacts DIR] [--offline] [--update-lock]
           [--qmp-port 4920] [--hook-port 9320] [--smp 2] [--memory 3072] [--accel auto|whpx|tcg]

INSTALLED.qcow2: the ext4 pkg base (tests/test_x64_services.py --keep-installed; D:\\nexustest\\pkgs\\pkgbase\\installed.qcow2
here), never written: each batch boots WORK/<batch>/stage.qcow2 (this tree's services, Aurora, test hook) + an overlay.
Two boots per batch (tests/appsweep_guest.sh is the guest half):
  install  the hook (root) apt-installs every package of the batch through this script's caching proxy and installs the
           pinned artifacts (tests/appsweep-lock.json: vendor .debs, tarballs, wheels, npm tarballs, AppImages)
  run      Aurora + greeter (the host signs in); each application as the desktop user in the session: start, window
           (`aurora-app ctl windows`), screenshot (WORK/<batch>/shots), one real task (convert/export/render/build/
           play/edit+save), Alt+F4 closes it and the process must exit. Sound goes to WORK/<batch>/audio.wav.
Verdicts: PASS (window + task + clean close), CAVEAT (works, with the caveat named), FAIL (+ the cause seen). The host
also checks every uploaded output (image size, zip/PDF/WAV structure), counts USER_FAULT/KERNEL_FAULT/ENOSYS lines.
Results: WORK/<batch>/result.json, WORK/matrix.json + WORK/matrix.md (every batch result found in WORK).

Reproducible: the apt proxy keeps every index and package it served in --apt-cache (default
D:\\nexustest\\wave3b\\ws_app3b_apt) and never refreshes a cached index, so a rerun resolves the same versions offline
(--offline: no network at all; a missing package is 404). The pinned versions of the last --update-lock run are in
tests/appsweep-lock.json ("packages"); a rerun reports every version that differs. Python wheels and npm tarballs are
served by this script as a PEP 503 index (/pypi/simple) and an npm registry (/npm); git clones over HTTPS from this
script's TLS server (a throwaway CA is added in the guest).
pkg-style: run it under C:\\nexustest\\wave2\\pkgvm_lock.py (one batch per lock is fair to the other agents)."""
from pathlib import Path
import argparse, array, base64, datetime, hashlib, http.server, json, math, re, shutil, ssl, struct, subprocess, sys
import threading, time, urllib.error, urllib.parse, urllib.request, wave, zlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import pkg_vm  # noqa: E402

LOCK = ROOT / 'tests' / 'appsweep-lock.json'
GUEST = ROOT / 'tests' / 'appsweep_guest.sh'
COMMON = ['xwayland', 'unzip', 'fonts-dejavu-core', 'libgl1-mesa-dri', 'qtwayland5', 'qt6-wayland']   # every batch: Aurora's X display, zip checks, a font, Mesa, Qt's Wayland plugins (Recommends of the Qt apps)
SHARED_APT = [Path(r'D:\nexustest\pkgs\pkg-cache\apt-proxy')]   # read only: other agents' proxy caches (never written)


def app(batch, cat, label, pkgs, settle=4, keys=None, outputs=None, artifacts=(), audio=False, source='Debian 13'):
    return dict(batch=batch, cat=cat, label=label, pkgs=pkgs.split(), settle=settle, keys=keys or [], outputs=outputs or {},
                artifacts=list(artifacts), audio=audio, source=source)


APPS = {
    'writer': app('desktop', 'Office', 'LibreOffice Writer', 'libreoffice-writer libreoffice-gtk3', 6, outputs={'writer.odt': 'zip:content.xml', 'writer.pdf': 'pdf'}),
    'calc': app('desktop', 'Office', 'LibreOffice Calc', 'libreoffice-calc libreoffice-gtk3', 6, outputs={'calc.ods': 'zip:content.xml'}),
    'evince': app('desktop', 'Office', 'Evince', 'evince', outputs={'evince-thumb.png': 'image'}),
    'thunderbird': app('desktop', 'Office', 'Thunderbird', 'thunderbird', 6),
    'firefox': app('desktop', 'Browsers', 'Firefox ESR', 'firefox-esr', 6),
    'chromium': app('desktop', 'Browsers', 'Chromium', 'chromium', 6),
    'thunar': app('desktop', 'Utilities', 'Thunar', 'thunar'),
    'foot': app('desktop', 'Utilities', 'foot', 'foot', 2),
    'xterm': app('desktop', 'Utilities', 'xterm', 'xterm', 2),
    'mousepad': app('desktop', 'Utilities', 'Mousepad', 'mousepad', keys=[('key', 'ctrl', 'end'), ('type', ' edited by the app sweep'), ('key', 'ctrl', 's'), ('sleep', 2)]),
    'fileroller': app('desktop', 'Utilities', 'File Roller', 'file-roller zip'),
    'htop': app('desktop', 'Utilities', 'htop', 'htop foot', 3, keys=[('key', 'f10')]),
    'keepassxc': app('desktop', 'Utilities', 'KeePassXC', 'keepassxc'),
    'transmission': app('desktop', 'Utilities', 'Transmission', 'transmission-gtk'),
    'filezilla': app('desktop', 'Utilities', 'FileZilla', 'filezilla'),
    'gimp': app('graphics', 'Graphics', 'GIMP', 'gimp python3-gi gir1.2-gimp-3.0', 6, outputs={'gimp.jpg': 'image:160x120'}),
    'inkscape': app('graphics', 'Graphics', 'Inkscape', 'inkscape', 6, outputs={'inkscape.png': 'image:200x150'}),
    'krita': app('graphics', 'Graphics', 'Krita', 'krita', 8, outputs={'krita.jpg': 'image:320x240'}),
    'blender': app('graphics', 'Graphics', 'Blender', 'blender', 8, outputs={'blender.png': 'image:160x120'}),
    'darktable': app('graphics', 'Graphics', 'darktable', 'darktable', 6, outputs={'darktable.jpg': 'image'}),
    'mpv': app('media', 'Media', 'mpv', 'mpv ffmpeg', 3, audio=True),
    'vlc': app('media', 'Media', 'VLC', 'vlc ffmpeg', 4, audio=True),
    'audacity': app('media', 'Media', 'Audacity', 'audacity', 5, outputs={'audacity.wav': 'wav'}, audio=True),
    'obs': app('media', 'Media', 'OBS Studio (PipeWire screen capture)', 'obs-studio pipewire wireplumber xdg-desktop-portal ffmpeg', 5,
               keys=[('key', 'ret')], outputs={'obs.mkv': ''}),
    'supertuxkart': app('media', 'Games', 'SuperTuxKart', 'supertuxkart', 10),
    'openttd': app('media', 'Games', 'OpenTTD (SDL2)', 'openttd openttd-opengfx', 6),
    'gcc': app('dev', 'Development', 'gcc + make (SQLite from source)', 'build-essential', artifacts=['sqlite.tar.gz']),
    'python': app('dev', 'Development', 'Python 3 venv + pip (numpy, pandas)', 'python3-venv', artifacts=['wheels']),
    'node': app('dev', 'Development', 'Node.js + npm', 'nodejs npm', artifacts=['npm']),
    'rust': app('dev', 'Development', 'Rust (rustc + cargo)', 'rustc cargo'),
    'go': app('dev', 'Development', 'Go', 'golang-go'),
    'java': app('dev', 'Development', 'OpenJDK (Swing)', 'default-jdk', 4),
    'git': app('dev', 'Development', 'git over HTTPS', 'git ca-certificates'),
    'gdb': app('dev', 'Development', 'gdb', 'gdb gcc libc6-dev'),
    'strace': app('dev', 'Development', 'strace', 'strace gcc libc6-dev'),
    'valgrind': app('dev', 'Development', 'valgrind', 'valgrind gcc libc6-dev'),
    'vscode': app('dev', 'Development', 'VS Code', '', 6, artifacts=['vscode.deb'], source='Microsoft .deb'),
    'fpfirefox': app('formats', 'Formats', 'Firefox (Flathub, GTK)', 'flatpak', 6, source='Flathub org.mozilla.firefox'),
    'fpghdesktop': app('formats', 'Formats', 'GitHub Desktop (Flathub, Electron)', 'flatpak', 8, source='Flathub io.github.shiftey.Desktop'),
    'aikrita': app('formats', 'Formats', 'Krita AppImage', 'fuse3 libfuse2t64', 8, outputs={'aikrita.jpg': 'image:320x240'}, artifacts=['krita.AppImage'], source='AppImage (download.kde.org)'),
    'aiinkscape': app('formats', 'Formats', 'Inkscape AppImage', 'fuse3 libfuse2t64', 6, outputs={'aiinkscape.png': 'image:200x150'}, artifacts=['inkscape.AppImage'], source='AppImage (inkscape.org)'),
    'steam': app('steam', 'Steam', 'Steam (steam-installer, i386 multiarch)', 'steam-installer', 5, artifacts=['steam.tar.gz'], source='Debian 13 contrib + Valve launcher'),
}
FLATPAKS = ['org.mozilla.firefox', 'io.github.shiftey.Desktop']   # both on org.freedesktop.Platform 25.08 (one runtime)
BATCH_SETTINGS = {'steam': {'components': 'main contrib non-free', 'i386': '1'},
                  'formats': {'extra': 'flatpak'}}
BATCHES = {}
for _name, _a in APPS.items(): BATCHES.setdefault(_a['batch'], []).append(_name)
APPS['diag'] = app('diag', 'Diagnostics', 'diagnostic script (--diag)', '')   # --diag FILE --pkgs "...": an investigation boot
BATCHES['diag'] = ['diag']
BATCHES['quick'] = ['foot', 'mousepad', 'htop', 'evince', 'gimp', 'python', 'git', 'gdb', 'strace', 'valgrind', 'mpv', 'firefox']
BATCH_ORDER = ['desktop', 'graphics', 'media', 'dev', 'formats', 'steam']

ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
ap.add_argument('work', type=Path); ap.add_argument('--base', type=Path, required=True)
ap.add_argument('--batches', default=''); ap.add_argument('--quick', action='store_true'); ap.add_argument('--apps', default='')
ap.add_argument('--apt-cache', type=Path, default=Path(r'D:\nexustest\wave3b\ws_app3b_apt'))
ap.add_argument('--artifacts', type=Path, default=Path(r'D:\nexustest\wave3b\ws_app3b_art'))
ap.add_argument('--flathub-cache', type=Path, default=Path(r'D:\nexustest\wave3b\ws_app3b_flathub'),
                help='Flathub objects/deltas/summaries this script proxied (frozen like the apt indices)')
ap.add_argument('--offline', action='store_true'); ap.add_argument('--update-lock', action='store_true')
ap.add_argument('--qmp-port', type=int, default=4920); ap.add_argument('--hook-port', type=int, default=9320)
ap.add_argument('--smp', type=int, default=2); ap.add_argument('--memory', default='3072')
ap.add_argument('--accel', default='auto', choices=('auto', 'whpx', 'tcg'))
ap.add_argument('--keep-overlay', action='store_true', help='keep WORK/<batch>/overlay.qcow2 (debugging; several GB)')
ap.add_argument('--diag', type=Path, help='batch diag: a shell script the run phase sources as root (files it leaves in /tmp/sweep/diag are uploaded)')
ap.add_argument('--pkgs', default='', help='batch diag: the Debian packages to install first')
args = ap.parse_args()
WORK = args.work.resolve(); WORK.mkdir(parents=True, exist_ok=True)
lock = json.loads(LOCK.read_text()) if LOCK.is_file() else {'artifacts': {}, 'packages': {}, 'debian': {}}
if args.quick: batches = ['quick']
elif args.batches == 'all': batches = BATCH_ORDER
elif args.batches: batches = args.batches.split(',')
else: raise SystemExit('name --batches or --quick')
for b in batches:
    if b not in BATCHES: raise SystemExit('unknown batch %s (known: %s)' % (b, ', '.join(BATCHES)))
only = set(filter(None, args.apps.split(',')))
APPS['diag']['pkgs'] = args.pkgs.split()


# ---------- sample files and artifacts -------------------------------------------------------------------------------
def sample_files(folder):
    from PIL import Image, ImageDraw
    folder.mkdir(parents=True, exist_ok=True)
    img = Image.new('RGB', (320, 240))
    d = ImageDraw.Draw(img)
    for y in range(240): d.line([(0, y), (319, y)], fill=(y, 120, 255 - y))
    d.rectangle([40, 40, 140, 120], fill=(250, 200, 0)); d.ellipse([180, 90, 290, 200], fill=(20, 160, 60))
    img.save(folder / 'sample.png')
    (folder / 'sample.svg').write_text('<svg xmlns="http://www.w3.org/2000/svg" width="400" height="300" viewBox="0 0 400 300">'
                                       '<rect width="400" height="300" fill="#2b6cb0"/><circle cx="200" cy="150" r="90" fill="#f6ad55"/>'
                                       '<text x="200" y="160" font-family="DejaVu Sans" font-size="28" text-anchor="middle" fill="#1a202c">NexusOS</text></svg>\n')
    objs = ['<< /Type /Catalog /Pages 2 0 R >>', '<< /Type /Pages /Kids [3 0 R] /Count 1 >>',
            '<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Contents 4 0 R /Resources << /Font << /F1 5 0 R >> >> >>',
            None, '<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>', '<< /Title (NexusOS sweep sample) /Producer (app3b) >>']
    text = b'BT /F1 36 Tf 72 720 Td (NexusOS sweep) Tj 0 -48 Td /F1 18 Tf (A one-page PDF for the application sweep.) Tj ET'
    objs[3] = '<< /Length %d >>\nstream\n%s\nendstream' % (len(text), text.decode())
    pdf = b'%PDF-1.4\n'; offsets = []
    for i, o in enumerate(objs, 1): offsets.append(len(pdf)); pdf += b'%d 0 obj\n%s\nendobj\n' % (i, o.encode())
    xref = len(pdf)
    pdf += b'xref\n0 %d\n0000000000 65535 f \n' % (len(objs) + 1) + b''.join(b'%010d 00000 n \n' % o for o in offsets)
    pdf += b'trailer\n<< /Size %d /Root 1 0 R /Info 6 0 R >>\nstartxref\n%d\n%%%%EOF\n' % (len(objs) + 1, xref)
    (folder / 'sample.pdf').write_bytes(pdf)
    with wave.open(str(folder / 'sample.wav'), 'wb') as w:
        w.setnchannels(2); w.setsampwidth(2); w.setframerate(44100)
        w.writeframes(b''.join(struct.pack('<hh', v, v) for v in (int(12000 * math.sin(2 * math.pi * 440 * i / 44100)) for i in range(44100 * 3))))
    (folder / 'msg.eml').write_text('From: Sweep Sender <sender@example.com>\r\nTo: nexus@example.com\r\nSubject: Sweep test message\r\n'
                                    'Date: Sun, 15 Nov 2026 08:00:00 +0000\r\nMessage-ID: <sweep-1@example.com>\r\nMIME-Version: 1.0\r\n'
                                    'Content-Type: text/plain; charset=utf-8\r\n\r\nHello from the NexusOS application sweep.\r\n', newline='')
    (folder / 'leak.c').write_text('#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n'
                                   'static char* leaky(int n) { char* p = malloc(n); memset(p, \'x\', n); return p; }\n'
                                   'int main(void) { char* p = leaky(64); p[0] = \'y\'; printf("leak done %c\\n", p[0]); return 0; }\n')
    (folder / 'note.txt').write_text('line one of the sweep note\n')
    (folder / 'dbg.c').write_text(DBG_C)
    (folder / 'browser.html').write_bytes((ROOT / 'tests' / 'fixtures' / 'apps_browser_check.html').read_bytes())


DBG_C = r"""#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
static int square(int x) { int y = x * x; return y; }
static char* leaky(int n) { char* p = malloc(n); memset(p, 'x', n); return p; }
static void* worker(void* arg) { long id = (long)arg; volatile long s = 0; for (long i = 0; i < 200000; i++) s += square((int)(i % 7)) + id; return (void*)s; }
int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "threads")) { pthread_t t[3]; for (long i = 0; i < 3; i++) pthread_create(&t[i], 0, worker, (void*)i); for (int i = 0; i < 3; i++) pthread_join(t[i], 0); printf("threads done\n"); return 0; }
    if (!strcmp(mode, "sleep")) { if (argc > 2) prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0); printf("sleeping %d\n", getpid()); fflush(stdout); for (int i = 0; i < 120; i++) { sleep(1); square(i); } return 0; }
    if (!strcmp(mode, "fork")) {
        for (int i = 0; i < 3; i++) { pid_t p = fork(); if (!p) { int fd = open("/etc/hostname", O_RDONLY); char b[64]; ssize_t n = fd >= 0 ? read(fd, b, sizeof(b)) : -1; if (fd >= 0) close(fd); _exit(n > 0 ? 0 : 1); } }
        int ok = 1, st; while (wait(&st) > 0) if (!WIFEXITED(st) || WEXITSTATUS(st)) ok = 0;
        printf("forks done %d\n", ok); return ok ? 0 : 1;
    }
    char* p = leaky(64);
    int v = square(7);
    p[0] = 'y';
    printf("leak done %c %d\n", p[0], v);
    return 0;
}
"""


def artifact_path(name):
    entry = lock['artifacts'].get(name)
    if not entry: return None
    path = args.artifacts / entry.get('file', name)
    if not path.is_file():
        if args.offline: raise SystemExit('artifact %s missing and --offline' % name)
        print('fetch', entry['url'], flush=True)
        data = urllib.request.urlopen(urllib.request.Request(entry['url'], headers={'User-Agent': 'NexusOS-test-fetch'}), timeout=900).read()
        path.parent.mkdir(parents=True, exist_ok=True); part = path.with_name(path.name + '.part'); part.write_bytes(data); part.replace(path)
    data = path.read_bytes()
    if len(data) != entry['size'] or hashlib.sha256(data).hexdigest() != entry['sha256']: raise SystemExit('artifact %s does not match the lock' % name)
    return path


def kind_entries(kind): return {n: e for n, e in lock['artifacts'].items() if e.get('kind') == kind}


def tls_material(folder):
    """A throwaway CA and a server certificate for 10.0.2.2 (the git HTTPS server)."""
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.x509.oid import NameOID
    import ipaddress
    folder.mkdir(parents=True, exist_ok=True)
    if (folder / 'server.pem').is_file() and (folder / 'ca.crt').is_file(): return folder / 'ca.crt', folder / 'server.pem'
    now = datetime.datetime.now(datetime.timezone.utc)
    ca_key = ec.generate_private_key(ec.SECP256R1()); ca_name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, 'NexusOS app sweep test CA')])
    ca = (x509.CertificateBuilder().subject_name(ca_name).issuer_name(ca_name).public_key(ca_key.public_key()).serial_number(x509.random_serial_number())
          .not_valid_before(now - datetime.timedelta(days=1)).not_valid_after(now + datetime.timedelta(days=30))
          .add_extension(x509.BasicConstraints(ca=True, path_length=None), critical=True)
          .add_extension(x509.KeyUsage(digital_signature=True, key_cert_sign=True, crl_sign=True, content_commitment=False, key_encipherment=False,
                                       data_encipherment=False, key_agreement=False, encipher_only=False, decipher_only=False), critical=True)
          .sign(ca_key, hashes.SHA256()))
    key = ec.generate_private_key(ec.SECP256R1())
    cert = (x509.CertificateBuilder().subject_name(x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, '10.0.2.2')])).issuer_name(ca_name)
            .public_key(key.public_key()).serial_number(x509.random_serial_number())
            .not_valid_before(now - datetime.timedelta(days=1)).not_valid_after(now + datetime.timedelta(days=30))
            .add_extension(x509.SubjectAlternativeName([x509.IPAddress(ipaddress.ip_address('10.0.2.2'))]), critical=False)
            .add_extension(x509.ExtendedKeyUsage([x509.oid.ExtendedKeyUsageOID.SERVER_AUTH]), critical=False)
            .sign(ca_key, hashes.SHA256()))
    (folder / 'ca.crt').write_bytes(ca.public_bytes(serialization.Encoding.PEM))
    (folder / 'server.pem').write_bytes(cert.public_bytes(serialization.Encoding.PEM) +
                                        key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
    return folder / 'ca.crt', folder / 'server.pem'


def git_repo(folder):
    """A bare repository with two commits, prepared for git's dumb HTTP protocol (update-server-info)."""
    bare = folder / 'sweep.git'
    if (bare / 'info' / 'refs').is_file(): return bare
    shutil.rmtree(folder, ignore_errors=True); src = folder / 'src'; src.mkdir(parents=True)
    env = {'GIT_AUTHOR_NAME': 'Sweep', 'GIT_AUTHOR_EMAIL': 'sweep@example.com', 'GIT_COMMITTER_NAME': 'Sweep', 'GIT_COMMITTER_EMAIL': 'sweep@example.com',
           'GIT_AUTHOR_DATE': '2026-11-15T08:00:00Z', 'GIT_COMMITTER_DATE': '2026-11-15T08:00:00Z', 'PATH': __import__('os').environ['PATH']}
    run = lambda *a, cwd=src: subprocess.run(['git', *a], cwd=cwd, env=env, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    run('init', '-q', '-b', 'main'); (src / 'README').write_text('sweep repository\n'); run('add', 'README'); run('commit', '-qm', 'first')
    (src / 'hello.c').write_text('int main(void) { return 0; }\n'); run('add', 'hello.c'); run('commit', '-qm', 'second')
    run('clone', '-q', '--bare', str(src), str(bare), cwd=folder); run('update-server-info', cwd=bare)
    return bare


# ---------- the host server: hook, files, gates, events, uploads, apt proxy, PyPI index, npm registry -------------------
class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, port, files):
        self.files = files; self.gates = set(); self.events = []; self.uploads = {}; self.refused = []; self.hook = b''
        self.apt = {'cached': 0, 'shared': 0, 'fetched': 0, 'missing': []}; self.browser = None; self.lock_ = threading.Lock()
        self.flathub = {'cached': 0, 'fetched': 0, 'bytes': 0, 'missing': 0}
        server = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'
            def log_message(self, *a): pass
            def reply(self, code, body=b'', kind='application/octet-stream'):
                self.send_response(code); self.send_header('content-type', kind); self.send_header('content-length', str(len(body)))
                self.send_header('cache-control', 'no-store'); self.end_headers()
                if self.command != 'HEAD': self.wfile.write(body)
            def do_HEAD(self): self.do_GET()
            def do_CONNECT(self): server.refused.append('CONNECT ' + self.path); self.reply(403)
            def do_GET(self):
                url = urllib.parse.urlsplit(self.path); host = url.hostname if url.scheme == 'http' else None
                if host and not host.startswith('10.0.2.2'): return self.proxy(host, url.path)
                path = urllib.parse.unquote(url.path)
                if path == '/hook.sh': return self.reply(200, server.hook, 'text/plain')
                if path.startswith('/gate/'): return self.reply(200 if path[6:] in server.gates else 404, b'gate\n', 'text/plain')
                if path == '/files/browser-result.txt':
                    with server.lock_: text, server.browser = server.browser, None; server.gates.discard('browser-done')
                    return self.reply(200, (text or 'none').encode(), 'text/plain')
                if path.startswith('/files/'):
                    source = server.files.get(path[7:])
                    if source is None: return self.reply(404)
                    body = source() if callable(source) else source.read_bytes() if isinstance(source, Path) else source
                    kinds = {'.html': 'text/html; charset=utf-8', '.txt': 'text/plain', '.sh': 'text/plain', '.png': 'image/png', '.svg': 'image/svg+xml', '.pdf': 'application/pdf'}
                    return self.reply(200, body, kinds.get(Path(path).suffix, 'application/octet-stream'))
                if path.startswith('/flathub/'): return self.flathub(path[9:])
                if path.startswith('/pypi/simple/'): return self.pypi(path[13:].strip('/'))
                if path.startswith('/npm/'): return self.npm(path[5:])
                return self.reply(404)
            def do_POST(self):
                body = self.rfile.read(int(self.headers.get('content-length', 0)))
                path = urllib.parse.unquote(urllib.parse.urlsplit(self.path).path)
                if path.startswith('/event/'): server.events.append((time.time(), path[7:], body)); return self.reply(204)
                if path.startswith('/upload/') and re.fullmatch(r'[\w.+-]+', path[8:]): server.uploads[path[8:]] = body; return self.reply(204)
                if path == '/result':   # the browser check page (tests/fixtures/apps_browser_check.html)
                    try: message = json.loads(body)
                    except ValueError: message = {}
                    if message.get('kind') == 'done': server.browser_done(message.get('data') or {})
                    return self.reply(204)
                return self.reply(404)
            def flathub(self, rest):
                """Caching proxy for https://dl.flathub.org/<rest> (ostree over plain HTTP from the guest; ostree checks the
                GPG-signed summary/commits itself). Every file is kept and never refreshed, the summary included."""
                parts = [p for p in rest.split('/') if p]
                if not parts or parts[0] != 'repo' or any(p in ('.', '..') or ':' in p or '\\' in p for p in parts): return self.reply(400)
                mine = args.flathub_cache.joinpath(*parts)
                if mine.is_file(): server.flathub['cached'] += 1; return self.reply(200, mine.read_bytes())
                if args.offline: server.flathub['missing'] += 1; return self.reply(404)
                try:
                    with urllib.request.urlopen(urllib.request.Request('https://dl.flathub.org/' + '/'.join(parts), headers={'User-Agent': 'NexusOS-test-proxy'}), timeout=600) as r: body = r.read()
                except urllib.error.HTTPError as e: return self.reply(e.code)
                except OSError: return self.reply(502)
                server.flathub['fetched'] += 1; server.flathub['bytes'] += len(body)
                mine.parent.mkdir(parents=True, exist_ok=True)
                part = mine.with_name('%s.part.%d' % (mine.name, threading.get_ident())); part.write_bytes(body)
                try: part.replace(mine)
                except OSError: part.unlink(missing_ok=True)
                return self.reply(200, body)
            def pypi(self, project):
                project = re.sub(r'[-_.]+', '-', project.lower()); links = []
                for name, e in kind_entries('wheel').items():
                    if re.sub(r'[-_.]+', '-', e['project'].lower()) == project:
                        links.append('<a href="/files/%s#sha256=%s">%s</a><br>' % (name, e['sha256'], name))
                if not links: return self.reply(404)
                return self.reply(200, ('<!doctype html><html><body>%s</body></html>' % ''.join(links)).encode(), 'text/html')
            def npm(self, rest):
                if rest.startswith('-/'):
                    entry = kind_entries('npm').get(rest[2:])
                    return self.reply(200, artifact_path(rest[2:]).read_bytes()) if entry else self.reply(404)
                name = urllib.parse.unquote(rest).strip('/'); versions = {}
                for file, e in kind_entries('npm').items():
                    if e['package'] != name: continue
                    import tarfile, io
                    data = artifact_path(file).read_bytes()
                    with tarfile.open(fileobj=io.BytesIO(data)) as t: meta = json.loads(t.extractfile('package/package.json').read())
                    meta['dist'] = {'tarball': '%s/npm/-/%s' % (server.host_url, file), 'shasum': hashlib.sha1(data).hexdigest(),
                                    'integrity': 'sha512-' + base64.b64encode(hashlib.sha512(data).digest()).decode()}
                    versions[meta['version']] = meta
                if not versions: return self.reply(404)
                latest = sorted(versions, key=lambda v: [int(x) for x in re.findall(r'\d+', v)])[-1]
                return self.reply(200, json.dumps({'name': name, 'dist-tags': {'latest': latest}, 'versions': versions}).encode(), 'application/json')
            def proxy(self, host, path):
                if host != 'deb.debian.org': server.refused.append(host + path); return self.reply(403)
                parts = [p for p in path.split('/') if p]
                if not parts or any(p in ('.', '..') or ':' in p or '\\' in p for p in parts): return self.reply(400)
                mine = args.apt_cache.joinpath(host, *parts)
                if mine.is_file(): server.apt['cached'] += 1; return self.reply(200, mine.read_bytes())
                volatile = '/dists/' in path and '/by-hash/' not in path
                body = None
                if not volatile:
                    for shared in SHARED_APT:
                        f = shared.joinpath(host, *parts)
                        if f.is_file(): body = f.read_bytes(); server.apt['shared'] += 1; break
                if body is None and not args.offline:
                    for url in ['https://%s%s' % (host, path)] + ([] if volatile or not lock.get('debian', {}).get('snapshot') else
                                                                  ['https://snapshot.debian.org/archive/%s/%s/%s' % (parts[0], lock['debian']['snapshot'], '/'.join(parts[1:]))]):
                        try:
                            with urllib.request.urlopen(urllib.request.Request(url, headers={'User-Agent': 'NexusOS-test-proxy'}), timeout=600) as r: body = r.read()
                            server.apt['fetched'] += 1; break
                        except urllib.error.HTTPError as e:
                            if e.code != 404: return self.reply(502)
                        except OSError: return self.reply(502)
                if body is None: server.apt['missing'].append(path); return self.reply(404)
                mine.parent.mkdir(parents=True, exist_ok=True)
                part = mine.with_name('%s.part.%d' % (mine.name, threading.get_ident())); part.write_bytes(body)
                try: part.replace(mine)
                except OSError: part.unlink(missing_ok=True)
                return self.reply(200, body)
        super().__init__(('127.0.0.1', port), Handler); self.port = port; self.host_url = 'http://10.0.2.2:%d' % port
        threading.Thread(target=self.serve_forever, daemon=True).start()

    def browser_done(self, data):
        js = data.get('js') or {}; canvas = data.get('canvas') or {}
        ok = js and all(v.get('ok') for v in js.values()) and canvas.get('ok')
        text = '%s: JS checks %s (sieve %s ms), canvas %s fps %s; UA %s' % ('ok' if ok else 'failed', 'pass' if js and all(v.get('ok') for v in js.values()) else 'FAIL',
                                                                        (js.get('sieve') or {}).get('ms'), canvas.get('fps'), 'pixel ok' if canvas.get('ok') else 'pixel WRONG',
                                                                        str(data.get('ua', ''))[:90])
        with self.lock_: self.browser = text; self.gates.add('browser-done')

    def close(self): self.shutdown(); self.server_close()


class GitTls(http.server.ThreadingHTTPServer):
    """Static HTTPS server for the dumb git repository (TLS with the throwaway CA's certificate)."""
    daemon_threads = True

    def __init__(self, port, root, pem):
        folder = Path(root)

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'
            def log_message(self, *a): pass
            def do_GET(self):
                path = urllib.parse.unquote(urllib.parse.urlsplit(self.path).path); f = (folder / path.lstrip('/')).resolve()
                if folder.resolve() not in f.parents or not f.is_file(): self.send_error(404); return
                body = f.read_bytes(); self.send_response(200); self.send_header('content-length', str(len(body))); self.end_headers(); self.wfile.write(body)
        super().__init__(('127.0.0.1', port), Handler)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); context.load_cert_chain(str(pem))
        self.socket = context.wrap_socket(self.socket, server_side=True)
        threading.Thread(target=self.serve_forever, daemon=True).start()


# ---------- host checks ------------------------------------------------------------------------------------------------
def check_output(kind, data):
    """'' when the uploaded output is what the task should have made, else what is wrong."""
    import io, zipfile
    if not data: return 'missing'
    try:
        if kind.startswith('image'):
            from PIL import Image
            with Image.open(io.BytesIO(data)) as im:
                im.load(); size = '%dx%d' % im.size
                if ':' in kind and size != kind.split(':')[1]: return 'size %s, want %s' % (size, kind.split(':')[1])
                extrema = im.convert('L').getextrema()
                if extrema[0] == extrema[1]: return 'a blank %s image' % size
            return ''
        if kind.startswith('zip'):
            with zipfile.ZipFile(io.BytesIO(data)) as z:
                if ':' in kind and kind.split(':')[1] not in z.namelist(): return 'no %s in the zip' % kind.split(':')[1]
                if z.testzip(): return 'corrupt zip'
            return ''
        if kind == 'pdf': return '' if data[:5] == b'%PDF-' and b'%%EOF' in data[-1024:] else 'not a complete PDF'
        if kind == 'wav':
            with wave.open(io.BytesIO(data)) as w: return '' if w.getnframes() > 0 else 'empty WAV'
    except Exception as e:   # noqa: BLE001
        return 'unreadable: %r' % e
    return ''


def sound_seconds(path, start_bytes=0):
    """Seconds of non-silent sound in the WAV capture (QEMU's wav audiodev) after byte offset start_bytes."""
    try: data = path.read_bytes()
    except OSError: return 0.0, 0
    if len(data) < 44: return 0.0, len(data)
    channels, rate = struct.unpack('<H', data[22:24])[0], struct.unpack('<I', data[24:28])[0]
    begin = max(44, start_bytes - start_bytes % 4)
    pcm = array.array('h', data[begin:begin + (len(data) - begin) // 2 * 2]); step = max(1, rate * channels // 10)
    return sum(1 for i in range(0, len(pcm), step) if max((abs(x) for x in pcm[i:i + step]), default=0) > 800) / 10, len(data)


def faults_by_image(log):
    """USER_FAULT records with the image they faulted in (the kernel's FAULT_IMAGE line follows the USER_FAULT line)."""
    out = []
    lines = log.splitlines()
    for i, line in enumerate(lines):
        if 'USER_FAULT' in line:
            extra = ' '.join(l.strip() for l in lines[i + 1:i + 4] if 'FAULT_IMAGE' in l or 'CALLER_IMAGE' in l)
            out.append((line.strip() + ' ' + extra)[:400])
    return out


def wait_quiet():
    """No new VM while the host is held quiet (D:\\nexustest\\wave3\\QUIET_HOST.txt, unless its owner line names app3b):
    the lead's perf measurements and the user's games."""
    flag = Path(r'D:\nexustest\wave3\QUIET_HOST.txt'); said = False
    while flag.exists():
        try: owner = flag.read_text(errors='replace').splitlines()[0].strip()
        except (OSError, IndexError): owner = ''
        if owner == 'owner=app3b': return
        if not said: print('waiting: %s exists (%s)' % (flag, owner), flush=True); said = True
        time.sleep(30)


# ---------- one batch ----------------------------------------------------------------------------------------------------
def run_batch(batch):
    names = [a for a in BATCHES[batch] if not only or a in only]
    bdir = WORK / batch; bdir.mkdir(parents=True, exist_ok=True); shots = bdir / 'shots'; shots.mkdir(exist_ok=True)
    result = {'batch': batch, 'apps': {}, 'started': time.strftime('%Y-%m-%d %H:%M:%S'), 'host': {}}
    files = {}
    sample_dir = WORK / 'files'; sample_files(sample_dir)
    for f in sample_dir.iterdir(): files[f.name] = f
    ca, pem = tls_material(WORK / 'tls'); files['sweep-ca.crt'] = ca
    repo = git_repo(WORK / 'git')
    pkgs_lines = ['base ' + ' '.join(COMMON)] + ['%s %s' % (n, ' '.join(APPS[n]['pkgs'])) for n in names if APPS[n]['pkgs']]
    files['pkgs.txt'] = ('\n'.join(pkgs_lines) + '\n').encode()
    art_lines = []
    for n in names:
        for a in APPS[n]['artifacts']:
            if a == 'wheels':
                for w in kind_entries('wheel'): files[w] = artifact_path(w)
            elif a == 'npm':
                for t in kind_entries('npm'): artifact_path(t)
            elif a == 'vscode.deb':
                deb = [k for k, e in lock['artifacts'].items() if e.get('kind') == 'deb' and k.startswith('code_')][0]
                files['vscode.deb'] = artifact_path(deb); art_lines.append('vscode.deb deb -')
            elif a.endswith('.AppImage'):
                files[a] = artifact_path(a); art_lines.append('%s file /home/nexus/Applications/%s' % (a, a))
            else: files[a] = artifact_path(a)
    files['artifacts.txt'] = ('\n'.join(art_lines) + '\n').encode() if art_lines else b''
    if args.diag: files['diag.sh'] = args.diag.read_bytes().replace(b'\r\n', b'\n')
    settings = BATCH_SETTINGS.get(batch, {})
    if any(APPS[n]['batch'] == 'formats' and n.startswith('fp') for n in names):   # Flathub through this script's proxy
        repo_file = args.flathub_cache / 'flathub.flatpakrepo'
        if not repo_file.is_file():
            if args.offline: raise SystemExit('no cached flathub.flatpakrepo and --offline')
            repo_file.parent.mkdir(parents=True, exist_ok=True)
            repo_file.write_bytes(urllib.request.urlopen(urllib.request.Request('https://dl.flathub.org/repo/flathub.flatpakrepo', headers={'User-Agent': 'NexusOS-test-fetch'}), timeout=120).read())
        files['flathub.flatpakrepo'] = lambda: re.sub(rb'(?m)^Url=.*$', ('Url=http://10.0.2.2:%d/flathub/repo/' % args.hook_port).encode(), repo_file.read_bytes())
        refs = ' '.join(r for r, n in zip(FLATPAKS, ('fpfirefox', 'fpghdesktop')) if n in names)
        files['install-extra.sh'] = ('fetch flathub.flatpakrepo $S/flathub.flatpakrepo\n'
                                     'flatpak remote-add --system --if-not-exists flathub $S/flathub.flatpakrepo > $S/fp-remote.log 2>&1; echo "SWEEPAPT flathub remote rc=$? $(tailof $S/fp-remote.log 200)"\n'
                                     't0=$(date +%%s); flatpak install -y --noninteractive --system flathub %s > $S/fp-install.log 2>&1; rc=$?\n'
                                     'echo "SWEEPAPT flatpak install rc=$rc seconds=$(( $(date +%%s) - t0 )) $(tailof $S/fp-install.log 300)"; up fp-install.log $S/fp-install.log\n'
                                     'flatpak list --system --columns=application,version,branch,runtime > $S/fp-list.txt 2>&1; echo "SWEEPAPT flatpak list $(tr \'\\n\' \';\' < $S/fp-list.txt | cut -c1-500)"; up fp-list.txt $S/fp-list.txt\n'
                                     % refs).encode()
    server = Server(args.hook_port, files)
    git = GitTls(args.hook_port + 2, WORK / 'git', pem)
    guest = GUEST.read_bytes().replace(b'\r\n', b'\n')
    def hook(phase):
        prelude = 'H=%s\nPHASE=%s\nBATCH=%s\nAPPS="%s"\nCOMPONENTS="%s"\nI386="%s"\nGITURL=https://10.0.2.2:%d/sweep.git\n' % (
            server.host_url, phase, batch, ' '.join(names), settings.get('components', ''), settings.get('i386', ''), args.hook_port + 2)
        return prelude.encode() + guest
    vm = None; audio = bdir / 'audio.wav'
    try:
        print('[%s] stage overlay: %d blocks' % (batch, pkg_vm.edit_overlay(args.base.resolve(), bdir / 'stage.qcow2', pkg_vm.refresh_services, nbd_port=args.hook_port + 1)), flush=True)
        # ---- boot 1: install
        wait_quiet(); server.hook = hook('install'); t0 = time.time()
        vm = pkg_vm.Vm(bdir, bdir / 'stage.qcow2', args.qmp_port, tag='install', accel=args.accel, smp=args.smp, memory=args.memory, hook_port=args.hook_port)
        vm.wait(r'SWEEP-INSTALL DONE', 0, 6600, fail=r'KERNEL_FAULT')
        vm.exited(300); install_log = vm.text(); vm.close(keep_overlay=True); vm = None
        result['host']['install_seconds'] = round(time.time() - t0)
        result['apt'] = dict(server.apt, missing=server.apt['missing'][:20]); result['flathub'] = dict(server.flathub)
        result['install'] = re.findall(r'^SWEEPAPT (.*)$', install_log, re.M)
        for line in result['install']: print('[%s] apt: %s' % (batch, line[:300]), flush=True)
        versions = {}
        for line in server.uploads.get('dpkg.txt', b'').decode('utf-8', 'replace').splitlines():
            p = line.split()
            if len(p) >= 2: versions[p[0]] = p[1]
        (bdir / 'dpkg.txt').write_bytes(server.uploads.get('dpkg.txt', b''))
        # ---- boot 2: the applications in the Aurora session
        wait_quiet(); server.hook = hook('run'); t0 = time.time(); audio.unlink(missing_ok=True)
        vm = pkg_vm.Vm(bdir, bdir / 'stage.qcow2', args.qmp_port, tag='run', accel=args.accel, smp=args.smp, memory=args.memory, hook_port=args.hook_port,
                       fresh_overlay=False, extra=['-audiodev', 'wav,id=snd0,path=' + str(audio), '-device', 'intel-hda', '-device', 'hda-duplex,audiodev=snd0'])
        seen = 0; done = False; audio_marks = {}; shots_taken = {}
        deadline = time.time() + 7000
        while time.time() < deadline and not done:
            if vm.proc.poll() is not None: break
            while seen < len(server.events) and not done:
                _, name, _ = server.events[seen]; seen += 1
                try:
                    if name == 'ready':
                        ok, detail = pkg_vm.greeter_login(vm, seconds=900); print('[%s] login: %s %s' % (batch, ok, detail), flush=True)
                        result['host']['login'] = detail; server.gates.add('login')
                    elif name.startswith('shot-'):
                        label = name[5:]; a = APPS.get(label.split('-')[0], {})
                        time.sleep(a.get('settle', 4)); vm.shot('shots/%s' % label); shots_taken[label] = 'shots/%s.png' % label
                        server.gates.add(name)
                    elif name.startswith('keys-'):
                        for step in APPS.get(name[5:], {}).get('keys', []):
                            if step[0] == 'key': vm.tap(*step[1:])
                            elif step[0] == 'type': vm.type(step[1])
                            elif step[0] == 'sleep': time.sleep(step[1])
                            time.sleep(.3)
                        server.gates.add(name)
                    elif name.startswith('close-'):   # close-APP-N: Alt+F4 on the focused window
                        vm.key('alt', True); vm.tap('f4'); vm.key('alt', False); server.gates.add(name)
                    elif name.startswith('audio-begin-'): audio_marks[name[12:]] = sound_seconds(audio)
                    elif name.startswith('audio-end-'):
                        a = name[10:]; before = audio_marks.get(a, (0.0, 0)); after = sound_seconds(audio)
                        audio_marks[a] = round(after[0] - before[0], 1)
                    elif name == 'done': done = True
                except Exception as e:   # noqa: BLE001  (a failed screenshot must not stop the run)
                    print('[%s] event %s failed: %r' % (batch, name, e), flush=True); server.gates.add(name)
            time.sleep(.5)
        try: vm.wait(r'SWEEP DONE', 0, 120, fail=None)
        except (TimeoutError, AssertionError): pass
        vm.exited(240); log = vm.text()
        result['host']['run_seconds'] = round(time.time() - t0)
        lines = re.findall(r'^SWEEP (\S+) (PASS|CAVEAT|FAIL) ?(.*)$', log, re.M)
        result['log'] = re.findall(r'^SWEEPLOG (.*)$', log, re.M)[:200]
        result['locked'] = len(re.findall(r'\[64\] AURORA LOCKED', log))   # the idle lock must stay off (login.conf lock_after=0)
        user_faults = faults_by_image(install_log + log)
        result['faults'] = user_faults[:40]
        result['kernel_faults'] = len(re.findall(r'KERNEL_FAULT', install_log + log))
        result['enosys'] = sorted({int(m, 16) if m.startswith('0x') else int(m) for m in re.findall(r'ENOSYS syscall=(\S+)', install_log + log) if re.fullmatch(r'(0x)?[0-9a-fA-F]+', m)})
        for name in names:
            got = [l for l in lines if l[0] == name]
            verdict, detail = (got[-1][1], got[-1][2]) if got else ('FAIL', 'no result line (the run ended before it)')
            a = APPS[name]; problems = []
            for upload, kind in a['outputs'].items():
                bad = check_output(kind, server.uploads.get(upload))
                if server.uploads.get(upload): (bdir / upload).write_bytes(server.uploads[upload])
                if bad: problems.append('%s: %s' % (upload, bad))
            if problems and verdict == 'PASS': verdict = 'FAIL'
            if problems: detail += ' | host: ' + '; '.join(problems)
            if a['audio']:
                s = audio_marks.get(name)
                detail += ' | sound in the capture: %s s' % s
                if verdict == 'PASS' and not (isinstance(s, float) and s >= 1.0): verdict = 'CAVEAT'; detail += ' (no sound reached the sound card)'
            pkgs = a['pkgs'] or (['code'] if name == 'vscode' else [])
            ver = {p: versions.get(p) for p in pkgs}
            mine = [f for f in user_faults if re.search(r'\b(%s)\b' % '|'.join(re.escape(p.split('-')[0]) for p in pkgs + [name]), f, re.I)]
            result['apps'][name] = {'label': a['label'], 'category': a['cat'], 'source': a['source'], 'verdict': verdict, 'detail': detail,
                                    'versions': ver, 'screenshots': sorted(v for k, v in shots_taken.items() if k.split('-')[0] == name), 'faults': mine[:3]}
            print('[%s] %-12s %-6s %s' % (batch, name, verdict, detail[:300]), flush=True)
        if args.update_lock:
            for name in names:
                lock['packages'][name] = {p: v for p, v in result['apps'][name]['versions'].items() if v}
            inrel = {}
            for f in args.apt_cache.joinpath('deb.debian.org').rglob('InRelease'):
                data = f.read_bytes(); m = re.search(rb'^Date: (.*)$', data, re.M)
                inrel[f.relative_to(args.apt_cache).as_posix()] = {'sha256': hashlib.sha256(data).hexdigest(), 'date': m.group(1).decode() if m else ''}
            lock['debian']['inrelease'] = inrel
            lock['debian'].setdefault('snapshot', time.strftime('%Y%m%dT000000Z', time.gmtime()))
            LOCK.write_text(json.dumps(lock, indent=1) + '\n')
        else:
            drift = {n: {p: (v, lock['packages'].get(n, {}).get(p)) for p, v in result['apps'][n]['versions'].items()
                         if lock['packages'].get(n, {}).get(p) and v != lock['packages'][n][p]} for n in names}
            result['version_drift'] = {k: v for k, v in drift.items() if v}
        result['refused'] = server.refused[:20]
    except Exception as error:   # noqa: BLE001
        result['error'] = repr(error); print('[%s] ERROR %r' % (batch, error), flush=True)
        if vm:
            try: vm.shot('shots/failure')
            except Exception: pass   # noqa: BLE001
    finally:
        if vm: vm.close(keep_overlay=args.keep_overlay)
        server.close(); git.shutdown(); git.server_close()
        if not args.keep_overlay:
            for n in ('overlay.qcow2', 'stage.qcow2'): (bdir / n).unlink(missing_ok=True)
    for name, up in server.uploads.items():
        if name.endswith(('.log', '.out')): (bdir / 'logs').mkdir(exist_ok=True); (bdir / 'logs' / name).write_bytes(up)
    result['finished'] = time.strftime('%Y-%m-%d %H:%M:%S')
    (bdir / 'result.json').write_text(json.dumps(result, indent=1))
    return result


def matrix():
    rows = {}
    for f in sorted(WORK.glob('*/result.json')):
        r = json.loads(f.read_text())
        for name, a in r.get('apps', {}).items(): rows[name] = dict(a, batch=r['batch'], when=r.get('finished', ''))
    (WORK / 'matrix.json').write_text(json.dumps(rows, indent=1))
    order = {'Office': 0, 'Graphics': 1, 'Media': 2, 'Browsers': 3, 'Development': 4, 'Utilities': 5, 'Games': 6, 'Formats': 7, 'Steam': 8}
    out = ['| Application | Category | Version | Source | Verdict | Detail |', '|---|---|---|---|---|---|']
    for name, a in sorted(rows.items(), key=lambda kv: (order.get(kv[1]['category'], 9), kv[0])):
        ver = ', '.join('%s %s' % (p, v) for p, v in a['versions'].items() if v)[:80]
        out.append('| %s | %s | %s | %s | %s | %s |' % (a['label'], a['category'], ver, a['source'], a['verdict'], a['detail'].replace('|', '/')[:400]))
    (WORK / 'matrix.md').write_text('\n'.join(out) + '\n')
    counts = {}
    for a in rows.values(): counts[a['verdict']] = counts.get(a['verdict'], 0) + 1
    return counts


failed = False
for b in batches:
    r = run_batch(b)
    failed |= bool(r.get('error')) or any(a['verdict'] == 'FAIL' for a in r['apps'].values())
counts = matrix()
print('MATRIX', ' '.join('%s=%d' % kv for kv in sorted(counts.items())), WORK / 'matrix.md', flush=True)
print('RESULT', 'PASS' if not failed else 'FAIL', flush=True)
sys.exit(1 if failed else 0)
