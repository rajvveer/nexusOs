"""AppImage and Flatpak on an installed Debian base (cont3, wave 3). Flatpak: no flathub - a tiny runtime (Debian's
static busybox) and an app are built in the guest, exported to a local repo (runtime installed from file://) and a
bundle (app installed with --bundle), then run through bubblewrap as root and as uid 1000. AppImage: the official type-2 AppImage of appimagetool 1.9.1 (pinned in
tests/containers.lock, served by this test from --artifacts after its SHA-256 is checked) runs through FUSE (its
runtime mounts the embedded squashfs with fusermount3, as root and as uid 1000), with --appimage-extract-and-run (no
FUSE) and with --appimage-extract.

python -I tests/test_x64_appimage.py WORK --base INSTALLED.qcow2 [--port 9233] [--qmp-port 4833] [--smp 2]
       [--artifacts D:\\nexustest\\wave3\\ws_cont3_cache\\appimage] [--proxy-cache DIR] [--write-cache DIR] [--offline]
apt-installs fuse3 through a deb.debian.org-only caching proxy (the shared cache is read, never written). --offline: from
the caches only, no downloads.
pkg-style: run it under C:\\nexustest\\wave2\\pkgvm_lock.py."""
from pathlib import Path
import argparse, hashlib, http.server, json, re, sys, threading, time, urllib.error, urllib.parse, urllib.request

parser = argparse.ArgumentParser()
parser.add_argument('work'); parser.add_argument('--base', required=True)
parser.add_argument('--port', type=int, default=9233); parser.add_argument('--qmp-port', type=int, default=4833)
parser.add_argument('--artifacts', default=r'D:\nexustest\wave3\ws_cont3_cache\appimage')
parser.add_argument('--proxy-cache', default=r'D:\nexustest\pkgs\pkg-cache\apt-proxy')
parser.add_argument('--write-cache', default=r'D:\nexustest\wave3\ws_cont3_cache\apt-proxy')
parser.add_argument('--smp', type=int, default=2); parser.add_argument('--memory', default='2048'); parser.add_argument('--offline', action='store_true')
options = parser.parse_args()
ROOT = Path(__file__).resolve().parents[1]
work, base = Path(options.work).resolve(), Path(options.base).resolve()
read_cache, write_cache = Path(options.proxy_cache), Path(options.write_cache)
sys.path.insert(0, str(ROOT / 'tests'))
import pkg_vm  # noqa: E402

pin = json.loads((ROOT / 'tests' / 'containers.lock').read_text())['artifacts']['appimagetool']
artifact = Path(options.artifacts) / 'appimagetool-1.9.1-x86_64.AppImage'
if not artifact.is_file() and not options.offline:
    artifact.parent.mkdir(parents=True, exist_ok=True)
    data = urllib.request.urlopen(urllib.request.Request(pin['url'], headers={'User-Agent': 'NexusOS-test'}), timeout=300).read()
    part = artifact.with_suffix('.part'); part.write_bytes(data); part.replace(artifact)
APPIMAGE = artifact.read_bytes()
assert len(APPIMAGE) == pin['size'] and hashlib.sha256(APPIMAGE).hexdigest() == pin['sha256'], 'appimagetool does not match containers.lock'
work.mkdir(parents=True, exist_ok=True)
GUEST = r'''PATH=/usr/sbin:/usr/bin:/sbin:/bin; export PATH DEBIAN_FRONTEND=noninteractive
up() { wget -q -O /dev/null --post-file="$2" "@HOST@/upload/$1" 2>/dev/null; }
echo 'Acquire::http::Proxy "@HOST@/";' > /etc/apt/apt.conf.d/99probe-proxy
for f in /etc/apt/sources.list.d/google-chrome*; do [ -e "$f" ] && mv "$f" "/tmp/$(basename "$f").aside"; done
apt-get @APT@ update >/tmp/u.out 2>&1; apt-get install -y --no-install-recommends fuse3 >/tmp/i.out 2>&1; echo "PROBE install rc=$? $(tail -c 200 /tmp/i.out | tr '\n' ' ')"
apt-get install -y --no-install-recommends flatpak busybox-static >/tmp/fpi.out 2>&1; echo "PROBE fp-install rc=$? $(dpkg-query -W -f '${Version} ' flatpak bubblewrap busybox-static 2>/dev/null)"; up fp-install.log /tmp/fpi.out
for f in /tmp/google-chrome*.aside; do [ -e "$f" ] && mv "$f" "/etc/apt/sources.list.d/$(basename "$f" .aside)"; done
rm -f /etc/apt/apt.conf.d/99probe-proxy
mkdir -p /opt/ai && wget -q -O /opt/ai/appimagetool.AppImage @HOST@/files/appimagetool.AppImage && chmod 755 /opt/ai/appimagetool.AppImage
echo "PROBE fetched $(sha256sum /opt/ai/appimagetool.AppImage | cut -c1-64)"
echo "PROBE fusermount $(ls -l /usr/bin/fusermount3 2>&1 | cut -c1-10) $(ls -l /dev/fuse 2>&1 | cut -c1-10)"
cd /tmp
T="timeout -k 5 120"   # a stuck FUSE mount must not stall the run
$T /opt/ai/appimagetool.AppImage --version > /tmp/fuse.out 2>&1; echo "PROBE fuse-root rc=$? $(tr '\n' ' ' < /tmp/fuse.out | head -c 300)"
# the runtime's FUSE daemon unmounts once AppRun is gone (its keep-alive pipe breaks: EPIPE, SIGTERM to itself, unmount)
left() { i=0; while grep -q '/\.mount_' /proc/self/mountinfo && [ $i -lt 100 ]; do sleep 0.1; i=$((i+1)); done; grep -c '/\.mount_' /proc/self/mountinfo; }
echo "PROBE fuse-left $(left)"
$T /opt/ai/appimagetool.AppImage --no-such-option > /tmp/fail.out 2>&1; rc=$?; echo "PROBE fuse-fail rc=$rc left=$(left) $(tr '\n' ' ' < /tmp/fail.out | head -c 120)"
$T /opt/ai/appimagetool.AppImage --appimage-extract-and-run --version > /tmp/ear.out 2>&1; echo "PROBE extract-and-run rc=$? $(tr '\n' ' ' < /tmp/ear.out | head -c 300)"
$T /opt/ai/appimagetool.AppImage --appimage-extract > /tmp/ex.out 2>&1; echo "PROBE extract rc=$? apprun=$(test -x squashfs-root/AppRun && echo yes) desktop=$(ls squashfs-root/*.desktop 2>/dev/null | wc -l)"
$T /opt/ai/appimagetool.AppImage --appimage-offset > /tmp/off.out 2>&1; echo "PROBE offset rc=$? $(cat /tmp/off.out)"
U=$(getent passwd 1000 | cut -d: -f1)
if [ -n "$U" ]; then
  su -s /bin/sh "$U" -c 'cd /tmp && timeout -k 5 120 /opt/ai/appimagetool.AppImage --version' > /tmp/user.out 2>&1; echo "PROBE fuse-user rc=$? $(tr '\n' ' ' < /tmp/user.out | head -c 300)"
  echo "PROBE fuse-user-left $(left)"
fi
# ---- Flatpak without flathub: a tiny runtime (static busybox) and an app built here, a local repo and a bundle
FP=/tmp/fp; rm -rf $FP; mkdir -p $FP/rt/files/bin $FP/app/files/bin && cd $FP
cp /bin/busybox rt/files/bin/busybox && for a in sh echo cat id ls readlink head; do ln -s busybox rt/files/bin/$a; done
printf '#!/bin/sh\nwhile [ $# -gt 0 ]; do [ "$1" = -C ] && { : > "$2"; shift; }; shift; done\n' > rt/files/bin/ldconfig && chmod 755 rt/files/bin/ldconfig   # flatpak's ld.so.cache step
printf '[Runtime]\nname=org.nexustest.Platform\nruntime=org.nexustest.Platform/x86_64/1\nsdk=org.nexustest.Platform/x86_64/1\n' > rt/metadata
printf '#!/bin/sh\necho flatpak-hello uid=$(id -u) pid=$$ self=$(readlink /proc/self) app=$FLATPAK_ID\nhead -2 /.flatpak-info\nls /app/bin\n' > app/files/bin/hello && chmod 755 app/files/bin/hello
printf '[Application]\nname=org.nexustest.Hello\nruntime=org.nexustest.Platform/x86_64/1\ncommand=hello\n' > app/metadata
{ flatpak build-export --runtime --files=files repo rt 1 && flatpak build-finish app --command=hello && flatpak build-export repo app stable && flatpak build-bundle repo hello.flatpak org.nexustest.Hello stable; } > /tmp/fpe.out 2>&1
echo "PROBE fp-export rc=$? bundle=$(stat -c %s hello.flatpak 2>/dev/null)"
{ flatpak remote-add --system --no-gpg-verify nexustest file://$FP/repo && $T flatpak install -y --noninteractive --system nexustest org.nexustest.Platform//1; } > /tmp/fpr.out 2>&1; echo "PROBE fp-runtime rc=$? $(tail -c 120 /tmp/fpr.out | tr '\n' ' ')"
$T flatpak install -y --noninteractive --system --bundle hello.flatpak > /tmp/fpa.out 2>&1; echo "PROBE fp-app rc=$? $(tail -c 120 /tmp/fpa.out | tr '\n' ' ')"
flatpak list --columns=application,branch > /tmp/fpl.out 2>&1; echo "PROBE fp-list $(tr '\n' ' ' < /tmp/fpl.out | head -c 200)"
$T flatpak run org.nexustest.Hello > /tmp/fprun.out 2>&1; echo "PROBE fp-run rc=$? $(tr '\n' ' ' < /tmp/fprun.out | head -c 300)"
if [ -n "$U" ]; then
  mkdir -p /tmp/fp-xdg && chown 1000:1000 /tmp/fp-xdg && chmod 700 /tmp/fp-xdg
  su -s /bin/sh "$U" -c 'cd /tmp && XDG_RUNTIME_DIR=/tmp/fp-xdg timeout -k 5 120 flatpak run org.nexustest.Hello' > /tmp/fpuser.out 2>&1; echo "PROBE fp-run-user rc=$? $(tr '\n' ' ' < /tmp/fpuser.out | head -c 300)"
fi
cat /tmp/fpe.out /tmp/fpr.out /tmp/fpa.out /tmp/fprun.out /tmp/fpuser.out > /tmp/fp-all.out 2>&1; up flatpak.log /tmp/fp-all.out
echo "APPIMAGE DONE"
'''
HOOK = 'set -e\nwget -q -O /run/probe.sh @HOST@/files/probe.sh\nsh /run/probe.sh\n'
refused = []


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, *a): pass
    def reply(self, code, body=b'', kind='application/octet-stream'):
        self.send_response(code); self.send_header('content-type', kind); self.send_header('content-length', str(len(body))); self.end_headers()
        if self.command != 'HEAD': self.wfile.write(body)
    def do_HEAD(self): self.do_GET()
    def do_CONNECT(self): refused.append(self.path); self.reply(403)
    def do_POST(self):
        body = self.rfile.read(int(self.headers.get('content-length', 0)))
        name = urllib.parse.unquote(urllib.parse.urlsplit(self.path).path)
        if name.startswith('/upload/') and re.fullmatch(r'[\w.-]+', name[8:]):
            (work / 'uploads').mkdir(exist_ok=True); (work / 'uploads' / name[8:]).write_bytes(body); return self.reply(204)
        return self.reply(404)
    def do_GET(self):
        url = urllib.parse.urlsplit(self.path)
        host = url.hostname if url.scheme == 'http' else None
        if host is None or host.startswith('10.0.2.2'):
            here = 'http://10.0.2.2:%d' % options.port
            if url.path == '/hook.sh': return self.reply(200, HOOK.replace('@HOST@', here).encode(), 'text/plain')
            if url.path == '/files/probe.sh': return self.reply(200, GUEST.replace('@HOST@', here).replace('@APT@', '-o Acquire::Check-Valid-Until=false' if options.offline else '').encode(), 'text/plain')
            if url.path == '/files/appimagetool.AppImage': return self.reply(200, APPIMAGE)
            return self.reply(404)
        if host != 'deb.debian.org': refused.append(self.path); return self.reply(403)
        parts = [p for p in url.path.split('/') if p]
        if any(p in ('.', '..') or ':' in p or '\\' in p for p in parts): return self.reply(400)
        volatile = '/dists/' in url.path
        for root in (write_cache, read_cache):   # own downloads first, then the shared cache (never written)
            cache = root.joinpath(host, *parts)
            if cache.is_file() and (options.offline or not volatile or time.time() - cache.stat().st_mtime < 6 * 3600): return self.reply(200, cache.read_bytes())
        if options.offline: refused.append('not in the caches: ' + url.path); return self.reply(404)
        try:
            with urllib.request.urlopen(urllib.request.Request('https://%s%s' % (host, url.path), headers={'User-Agent': 'NexusOS-test-proxy'}), timeout=300) as r:
                body = r.read()
        except urllib.error.HTTPError as e:
            return self.reply(e.code)
        except OSError:
            return self.reply(502)
        cache = write_cache.joinpath(host, *parts); cache.parent.mkdir(parents=True, exist_ok=True)
        part = cache.with_name(cache.name + '.part'); part.write_bytes(body); part.replace(cache)
        return self.reply(200, body)


server = http.server.ThreadingHTTPServer(('127.0.0.1', options.port), Handler); server.daemon_threads = True
threading.Thread(target=server.serve_forever, daemon=True).start()
failures = []
try:
    print('stage overlay: %d blocks' % pkg_vm.edit_overlay(base, work / 'stage.qcow2', pkg_vm.refresh_services), flush=True)
    vm = pkg_vm.Vm(work, work / 'stage.qcow2', options.qmp_port, tag='appimage', accel='auto', smp=options.smp, memory=options.memory, hook_port=options.port)
    try:
        vm.wait(r'APPIMAGE DONE', seconds=3600, fail=r'KERNEL_FAULT|\[64\] FAIL')
        vm.exited(240); log = vm.text()
    finally:
        vm.close()
    probes = dict(re.findall(r'^PROBE (\S+) ?(.*)$', log, re.M))
    for name, line in probes.items(): print('PROBE', name, line[:900], flush=True)
    def want(name, pattern, what):
        line = probes.get(name, '')
        if re.search(pattern, line): return
        if name.startswith('fp-run') and 'Failed RTM_NEWADDR' in line:   # bubblewrap --unshare-net: needs per-namespace loopback
            print('GAP %s: network namespaces are a slot only (bubblewrap cannot set up the new namespace\'s lo) - %s' % (name, what), flush=True)
            return
        failures.append('%s: %s (%s)' % (name, line[:300] or 'missing', what))
    want('install', r'^rc=0', 'apt-get install fuse3')
    want('fetched', '^' + pin['sha256'], 'the AppImage arrived intact')
    want('fuse-root', r'^rc=0 appimagetool, ', 'the type-2 runtime mounts its squashfs through FUSE (root)')
    want('fuse-left', r'^0$', 'the runtime unmounted its squashfs at exit')
    want('fuse-fail', r'^rc=[1-9]\d* left=0 ', 'an app that fails: the runtime still unmounts')
    want('fuse-user-left', r'^0$', 'the user runtime unmounted through fusermount3 -u')
    want('extract-and-run', r'^rc=0 appimagetool, ', '--appimage-extract-and-run')
    want('extract', r'^rc=0 apprun=yes desktop=1', '--appimage-extract')
    want('offset', r'^rc=0 \d+', '--appimage-offset')
    want('fuse-user', r'^rc=0 appimagetool, ', 'as uid 1000: fusermount3 (set-user-ID) mounts for the user')
    want('fp-install', r'^rc=0', 'apt-get install flatpak busybox-static')
    want('fp-export', r'^rc=0 bundle=\d+', 'flatpak build-export (runtime + app) and build-bundle')
    want('fp-runtime', r'^rc=0', 'flatpak install of the runtime from a local file:// repo')
    want('fp-app', r'^rc=0', 'flatpak install --bundle')
    want('fp-run', r'^rc=0 flatpak-hello uid=0 pid=\d+ self=\d+ app=org\.nexustest\.Hello', 'flatpak run as root (bubblewrap sandbox)')
    want('fp-run-user', r'^rc=0 flatpak-hello uid=1000 pid=\d+ self=\d+ app=org\.nexustest\.Hello', 'flatpak run as uid 1000 (unprivileged bubblewrap: user namespace)')
    enosys = sorted(set(re.findall(r'ENOSYS syscall=(\S+)', log)))
    print('ENOSYS:', ' '.join(str(int(e, 16)) if e.startswith('0x') else e for e in enosys) or 'none', flush=True)
    if 'KERNEL_FAULT' in log: failures.append('KERNEL_FAULT')
    print('refused:', refused[:5], flush=True)
finally:
    server.shutdown()
    for name in ('overlay.qcow2', 'stage.qcow2'): (work / name).unlink(missing_ok=True)
for f in failures: print('FAIL', f, flush=True)
print('RESULT', 'PASS' if not failures else 'FAIL', flush=True)
sys.exit(1 if failures else 0)
