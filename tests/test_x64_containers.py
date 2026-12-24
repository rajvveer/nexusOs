"""Container runtimes on an installed Debian base (cont3, wave 3): podman + crun (rootful and rootless), overlay storage
on the ext4 root, cgroup v2 limits, Docker Official Images pinned by digest (tests/containers.lock).

python -I tests/test_x64_containers.py WORK --base INSTALLED.qcow2 [--port 9231] [--qmp-port 4831] [--smp 2]
       [--memory 3072] [--proxy-cache DIR] [--write-cache DIR] [--phase all|core|nginx|rootless|docker (comma list; docker is opt-in)]
       [--offline]
INSTALLED.qcow2: an installed Debian base (tests/test_x64_services.py --keep-installed; shared read-only copy
D:\\nexustest\\pkgs\\pkgbase\\installed.qcow2). Boots it on a fresh overlay (the base is never written) with this tree's
kernel and services, apt-installs podman, crun, uidmap and catatonit through a deb.debian.org-only caching proxy (reads
--proxy-cache, never written; new downloads go to --write-cache), then as root:
  * nexusd puts every unit in its own cgroup (system.slice/<unit>);
  * podman info (cgroup v2, cgroupfs manager, overlay graph driver on ext4, crun);
  * pull alpine, debian:trixie, nginx and python by digest (registry-1.docker.io over HTTPS from the guest);
  * run (exit codes, stdin, env, workdir, user), exec into a running container, logs, restart policy, volumes (named +
    bind), --memory (OOM kill inside the container's cgroup), --pids-limit, --cpus (cpu.max), podman stats, podman build;
  * nginx on the host network, reached from the host through QEMU hostfwd;
  * python -c inside python:3.13-alpine;
then as uid 1000 (rootless): newuidmap/newgidmap from /etc/subuid, a user-namespace overlay (userxattr), run alpine.
--offline: no downloads. Packages come from the two caches only, and one image made of Debian's static busybox takes the
place of the pulled ones (the debian and python steps are left out, busybox httpd serves the page).
Each step prints "PROBE name ..." on the serial console; logs come back through POST /upload/NAME. Container networking
is the host network (netns=host): the kernel has no veth/bridge/NAT yet, so -p/--publish is not used.
pkg-style: run it under C:\\nexustest\\wave2\\pkgvm_lock.py (one pkg VM at a time on the host)."""
from pathlib import Path
import argparse, http.server, json, re, socket, sys, threading, time, urllib.error, urllib.parse, urllib.request

parser = argparse.ArgumentParser()
parser.add_argument('work'); parser.add_argument('--base', required=True)
parser.add_argument('--port', type=int, default=9231); parser.add_argument('--qmp-port', type=int, default=4831)
parser.add_argument('--web-port', type=int, default=9232)
parser.add_argument('--proxy-cache', default=r'D:\nexustest\pkgs\pkg-cache\apt-proxy')
parser.add_argument('--write-cache', default=r'D:\nexustest\wave3\ws_cont3_cache\apt-proxy')
parser.add_argument('--smp', type=int, default=2); parser.add_argument('--memory', default='3072')
parser.add_argument('--phase', default='all'); parser.add_argument('--offline', action='store_true')
options = parser.parse_args()
ROOT = Path(__file__).resolve().parents[1]
work, base = Path(options.work).resolve(), Path(options.base).resolve()
read_cache, write_cache = Path(options.proxy_cache), Path(options.write_cache)
uploads = work / 'uploads'
sys.path.insert(0, str(ROOT / 'tests'))
import pkg_vm  # noqa: E402

LOCK = json.loads((ROOT / 'tests' / 'containers.lock').read_text())
IMG = {name: 'docker.io/library/%s@%s' % (entry['repository'], entry['index_digest']) for name, entry in LOCK['images'].items()}
work.mkdir(parents=True, exist_ok=True); uploads.mkdir(parents=True, exist_ok=True)
PACKAGES = 'podman crun uidmap catatonit' + (' busybox-static' if options.offline else '')
WEB_TEXT = 'Page of the offline image' if options.offline else 'Welcome to nginx'
GUEST = r'''PATH=/usr/sbin:/usr/bin:/sbin:/bin; export PATH DEBIAN_FRONTEND=noninteractive HOME=/root
up() { wget -q -O /dev/null --post-file="$2" "@HOST@/upload/$1" 2>/dev/null; }
podman() { timeout -k 5 180 /usr/bin/podman "$@"; }   # a stuck container must not stall the whole run
echo 'Acquire::http::Proxy "@HOST@/";' > /etc/apt/apt.conf.d/99probe-proxy
for f in /etc/apt/sources.list.d/google-chrome*; do [ -e "$f" ] && mv "$f" "/tmp/$(basename "$f").aside"; done
apt-get @APT@ update >/tmp/u.out 2>&1; echo "PROBE apt-update rc=$?"
apt-get install -y --no-install-recommends @PACKAGES@ >/tmp/i.out 2>&1; rc=$?
echo "PROBE install rc=$rc $(tail -c 300 /tmp/i.out | tr '\n' ' ')"; up install.log /tmp/i.out
for f in /tmp/google-chrome*.aside; do [ -e "$f" ] && mv "$f" "/etc/apt/sources.list.d/$(basename "$f" .aside)"; done
rm -f /etc/apt/apt.conf.d/99probe-proxy
# ---- nexusd: one cgroup per unit
echo "PROBE nexusd-cgroups $(ls /sys/fs/cgroup/system.slice 2>&1 | tr '\n' ' ' | head -c 600)"
echo "PROBE testhook-cgroup $(cat /proc/self/cgroup)"
# ---- podman configuration: cgroupfs manager, file events, host network
mkdir -p /etc/containers
cat > /etc/containers/containers.conf <<'EOF'
[containers]
netns = "host"
log_driver = "k8s-file"
[engine]
cgroup_manager = "cgroupfs"
events_logger = "file"
runtime = "crun"
EOF
printf '[storage]\ndriver = "overlay"\nrunroot = "/run/containers/storage"\ngraphroot = "/var/lib/containers/storage"\n' > /etc/containers/storage.conf
podman info > /tmp/info.out 2>&1; rc=$?; up info.log /tmp/info.out
echo "PROBE info rc=$rc cgroup=$(grep -m1 cgroupVersion /tmp/info.out | tr -d ' ') manager=$(grep -m1 cgroupManager /tmp/info.out | tr -d ' ') driver=$(grep -m1 graphDriverName /tmp/info.out | tr -d ' ') runtime=$(grep -A1 -m1 'ociRuntime:' /tmp/info.out | tail -1 | tr -d ' ')"
# ---- images by digest
offline=@OFFLINE@
[ $offline = 1 ] || for i in @IMAGES@; do
  name=${i%%=*}; ref=${i#*=}
  podman pull -q "$ref" > /tmp/pull-$name.out 2>&1; rc=$?; up pull-$name.log /tmp/pull-$name.out
  echo "PROBE pull-$name rc=$rc $(tail -c 200 /tmp/pull-$name.out | tr '\n' ' ')"
done
A=@ALPINE@; D=@DEBIAN@; N=@NGINX@; P=@PYTHON@; WEB_LOG='GET / '
if [ $offline = 1 ]; then   # one image from Debian's static busybox
  r=/tmp/offroot; b=$(command -v busybox); mkdir -p $r/bin $r/etc $r/tmp $r/root $r/www $r/var/cache/apk; chmod 1777 $r/tmp
  cp "$b" $r/bin/busybox; for a in $("$b" --list); do [ $a = busybox ] || ln -s busybox $r/bin/$a; done
  echo 3.22-offline > $r/etc/alpine-release; echo 'root:x:0:0:root:/root:/bin/sh' > $r/etc/passwd; echo 'root:x:0:' > $r/etc/group; echo '@WEB_TEXT@' > $r/www/index.html
  tar -C $r -cf /tmp/offline.tar . && podman import -q /tmp/offline.tar localhost/offline:1 > /tmp/pull-alpine.out 2>&1
  echo "PROBE pull-alpine rc=$? $(tail -c 200 /tmp/pull-alpine.out | tr '\n' ' ')"
  A=localhost/offline:1; N="$A httpd -f -v -p 80 -h /www"; WEB_LOG='response:200'
fi
podman images --format '{{.Repository}} {{.Size}}' > /tmp/images.out 2>&1; echo "PROBE images $(cat /tmp/images.out | tr '\n' ',')"
want_phase() { case " @PHASE@ " in *" all "*|*" $1 "*) return 0;; esac; return 1; }
if want_phase core; then
# ---- run
podman --log-level=debug run --rm $A sh -c 'echo hello-alpine; cat /etc/alpine-release; cat /proc/self/cgroup' > /tmp/run1.out 2>&1; rc=$?; up run1.log /tmp/run1.out
echo "PROBE run-alpine rc=$rc $(grep -v 'level=' /tmp/run1.out | tr '\n' ' ' | head -c 300)"
crun --version > /tmp/crunv.out 2>&1; echo "PROBE crun-version rc=$? $(head -1 /tmp/crunv.out)"
(nexusctl journal 2>/dev/null || nexusctl logs 2>/dev/null) | grep -iE 'conmon|crun' | tail -80 > /tmp/journal.out; up journal.log /tmp/journal.out
podman run --rm $A sh -c 'exit 7'; echo "PROBE exit-code rc=$?"
echo stdin-data | podman run --rm -i $A cat > /tmp/stdin.out 2>&1; echo "PROBE stdin rc=$? $(cat /tmp/stdin.out)"
podman run --rm -e GREETING=hi -w /tmp -u 1234:5678 $A sh -c 'echo $GREETING $(pwd) $(id -u):$(id -g)' > /tmp/env.out 2>&1; echo "PROBE env rc=$? $(cat /tmp/env.out)"
[ $offline = 1 ] || podman run --rm $D sh -c '. /etc/os-release; echo $VERSION_CODENAME; ls /proc/1/ns | tr "\n" " "; hostname' > /tmp/deb.out 2>&1; echo "PROBE run-debian rc=$? $(cat /tmp/deb.out | tr '\n' ' ' | head -c 300)"
[ $offline = 1 ] || podman run --rm $P python3 -c 'import sys, sqlite3, json; print("py", sys.version.split()[0], json.dumps({"ok": sqlite3.sqlite_version is not None}))' > /tmp/py.out 2>&1; echo "PROBE python rc=$? $(tail -c 200 /tmp/py.out | tr '\n' ' ')"
# ---- detached, exec, logs, stats, restart
podman run -d --name svc $A sh -c 'i=0; while true; do echo tick $i; i=$((i+1)); sleep 1; done' > /tmp/d.out 2>&1; echo "PROBE detach rc=$? $(cut -c1-12 /tmp/d.out)"
sleep 3
podman exec svc sh -c 'echo exec-ok $(cat /proc/1/cmdline | tr "\0" " ")' > /tmp/exec.out 2>&1; echo "PROBE exec rc=$? $(cat /tmp/exec.out | head -c 200)"
podman logs svc > /tmp/logs.out 2>&1; echo "PROBE logs rc=$? lines=$(grep -c tick /tmp/logs.out)"
podman stats --no-stream --format '{{.Name}} {{.MemUsage}} {{.PIDs}}' svc > /tmp/stats.out 2>&1; echo "PROBE stats rc=$? $(cat /tmp/stats.out | head -c 200)"
podman stop -t 2 svc > /dev/null 2>&1; echo "PROBE stop rc=$?"; podman rm svc > /dev/null 2>&1
podman run -d --name rs --restart on-failure:3 $A sh -c 'sleep 1; exit 3' > /dev/null 2>&1; sleep 12
echo "PROBE restart $(podman inspect --format '{{.RestartCount}} {{.State.Status}} {{.State.ExitCode}}' rs 2>&1)"; podman rm -f rs > /dev/null 2>&1
# ---- volumes
podman volume create data > /dev/null 2>&1
podman run --rm -v data:/data $A sh -c 'echo persisted > /data/f' && podman run --rm -v data:/data $A cat /data/f > /tmp/vol.out 2>&1; echo "PROBE volume rc=$? $(cat /tmp/vol.out)"
mkdir -p /srv/bind && echo host-file > /srv/bind/h
podman run --rm -v /srv/bind:/b:Z $A sh -c 'cat /b/h; echo from-container > /b/c' > /tmp/bind.out 2>&1; echo "PROBE bind rc=$? $(cat /tmp/bind.out | tr '\n' ' ') host=$(cat /srv/bind/c 2>&1)"
# ---- limits (cgroup v2)
podman run --rm --memory 64m $A sh -c 'cat /sys/fs/cgroup/memory.max; x=a; while true; do x="$x$x"; done' > /tmp/mem.out 2>&1; echo "PROBE memory rc=$? $(head -c 100 /tmp/mem.out | tr '\n' ' ')"
podman run --rm --pids-limit 20 $A sh -c 'cat /sys/fs/cgroup/pids.max; for i in $(seq 1 40); do sleep 5 & done 2>/dev/null; echo forked; wait' > /tmp/pids.out 2>&1; echo "PROBE pids rc=$? $(head -c 300 /tmp/pids.out | tr '\n' ' ')"
podman run --rm --cpus 0.5 $A sh -c 'cat /sys/fs/cgroup/cpu.max; end=$(($(date +%s)+3)); while [ $(date +%s) -lt $end ]; do :; done; cat /sys/fs/cgroup/cpu.stat' > /tmp/cpu.out 2>&1; echo "PROBE cpus rc=$? $(tr '\n' ' ' < /tmp/cpu.out | head -c 300)"
fi
if want_phase nginx; then
{ podman run --rm $A sh -c 'grep -E "^(Cap|NoNew|Seccomp)" /proc/self/status; mkdir -p /var/cache/x && chown 101 /var/cache/x && echo CHOWN-NEW-OK; chown 101 /var/cache/apk 2>&1 && echo CHOWN-LOWER-DIR-OK';
  echo '== seccomp=unconfined'; podman run --rm --security-opt seccomp=unconfined $A sh -c 'mkdir -p /var/cache/x && chown 101 /var/cache/x && echo UNCONFINED-OK';
  echo '== privileged'; podman run --rm --privileged $A sh -c 'grep -E "^Cap" /proc/self/status; mkdir -p /var/cache/x && chown 101 /var/cache/x && echo PRIV-OK'; } > /tmp/chown.out 2>&1
echo "PROBE chown $(tr '\n' ' ' < /tmp/chown.out | head -c 600)"; up chown.log /tmp/chown.out
# the pid namespace of a container: its init is pid 1 and /proc shows its namespace
podman run --rm $A sh -c 'echo pid=$$ self=$(readlink /proc/self) one=$(tr "\0" " " < /proc/1/cmdline) ns=$(readlink /proc/self/ns/pid) n=$(ls -d /proc/[0-9]* | wc -l) user=$(readlink /proc/self/ns/user) map=$(head -1 /proc/self/uid_map | tr -s " " :)' > /tmp/pidns.out 2>&1; echo "PROBE pidns rc=$? $(head -c 400 /tmp/pidns.out | tr '\n' ' ') host=$(readlink /proc/self/ns/pid) hostuser=$(readlink /proc/self/ns/user)"
# ---- nginx on the host network (the host reaches it through hostfwd)
# a plain listener first: python's http.server in a container on the host network
if [ $offline = 0 ]; then
podman run -d --name pyhttp $P python3 -m http.server 8000 > /tmp/py.out 2>&1
i=0; while ! wget -q -t 1 -T 5 -O /tmp/pyindex.html http://127.0.0.1:8000/ 2>/tmp/pywget.err && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done
wget -q -t 1 -T 5 -O /tmp/pyindex.html http://127.0.0.1:8000/ 2>/tmp/pywget.err; echo "PROBE pyhttp rc=$? $(head -c 80 /tmp/pyindex.html | tr '\n' ' ') $(head -c 200 /tmp/pywget.err)"
{ cat /tmp/py.out; podman ps -a; podman logs pyhttp; cat /proc/net/tcp; } > /tmp/pydiag.out 2>&1; up pydiag.log /tmp/pydiag.out; podman rm -f pyhttp > /dev/null 2>&1
fi
podman run -d --name web $N > /tmp/web.out 2>&1; echo "PROBE nginx-start rc=$? $(tail -c 100 /tmp/web.out)"
i=0; while ! wget -q -t 1 -T 5 -O /tmp/index.html http://127.0.0.1:80/ 2>/dev/null && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done
echo "PROBE nginx-local $(grep -c '@WEB_TEXT@' /tmp/index.html 2>/dev/null)"
echo "PROBE web-ready"
i=0; while [ ! -e /run/web.done ] && [ $i -lt 120 ]; do wget -q -O /tmp/gate "@HOST@/gate/web-checked" 2>/dev/null && touch /run/web.done; sleep 1; i=$((i+1)); done
podman logs web > /tmp/weblog.out 2>&1; echo "PROBE nginx-log $(grep -c "$WEB_LOG" /tmp/weblog.out)"
{ echo '== podman ps'; podman ps -a; echo '== wget'; wget -S -t 1 -T 5 -O /dev/null http://127.0.0.1:80/ 2>&1; echo '== /proc/net/tcp'; cat /proc/net/tcp /proc/net/tcp6 2>&1;
  echo '== inside'; podman exec web sh -c 'ps; for p in /proc/[0-9]*; do echo $p $(cat $p/cmdline | tr "\0" " "); ls -l $p/fd 2>&1 | tail -n +2; done; cat /var/log/nginx/error.log' 2>&1;
  echo '== logs'; cat /tmp/weblog.out; } > /tmp/webdiag.out 2>&1; up webdiag.log /tmp/webdiag.out; podman rm -f web > /dev/null 2>&1
fi
if want_phase core; then
# ---- build
mkdir -p /tmp/ctx && printf 'FROM %s\nRUN echo built > /built && mkdir /app\nCOPY hello.txt /app/\nCMD cat /built /app/hello.txt\n' "$A" > /tmp/ctx/Containerfile && echo hello-build > /tmp/ctx/hello.txt
podman build -t localhost/demo:1 /tmp/ctx > /tmp/build.out 2>&1; rc=$?; up build.log /tmp/build.out; echo "PROBE build rc=$rc"
podman run --rm localhost/demo:1 > /tmp/demo.out 2>&1; echo "PROBE build-run rc=$? $(cat /tmp/demo.out | tr '\n' ' ')"
fi
if want_phase rootless; then
# ---- rootless (uid 1000)
U=$(getent passwd 1000 | cut -d: -f1); echo "PROBE rootless-user $U"
if [ -n "$U" ]; then
  grep -q "^$U:" /etc/subuid || echo "$U:100000:65536" >> /etc/subuid; grep -q "^$U:" /etc/subgid || echo "$U:100000:65536" >> /etc/subgid
  mkdir -p /run/user/1000 && chown 1000:1000 /run/user/1000 && chmod 700 /run/user/1000
  for img in $A; do podman save $img -o /tmp/alpine.tar >/dev/null 2>&1; chmod 644 /tmp/alpine.tar; done
  su -s /bin/sh "$U" -c 'podman() { timeout -k 5 180 /usr/bin/podman "$@"; }; export XDG_RUNTIME_DIR=/run/user/1000 HOME=$(getent passwd 1000 | cut -d: -f6); cd; podman --log-level=debug info > /tmp/rl-info.out 2>&1; echo "PROBE rootless-info rc=$? $(grep -m1 graphDriverName /tmp/rl-info.out | tr -d " ") $(grep -m1 -A3 idMappings /tmp/rl-info.out | tr -s " \n" " " | head -c 200)"; podman load -i /tmp/alpine.tar > /tmp/rl-load.out 2>&1; echo "PROBE rootless-load rc=$?"; podman --log-level=debug run --rm '"$A"' sh -c "id; cat /proc/self/uid_map; echo rootless-ok" > /tmp/rl-run.out 2>&1; echo "PROBE rootless-run rc=$? $(grep -v level= /tmp/rl-run.out | grep -E "uid=|^ *[0-9]|rootless-ok" | tr "\n" " " | head -c 300)"'
  up rl-info.log /tmp/rl-info.out; up rl-run.log /tmp/rl-run.out
  # where containers/storage's untar fails: a mkdir inside the layer directory, plain and after a self-bind in a new mount ns
  su -s /bin/sh "$U" -c 'export XDG_RUNTIME_DIR=/run/user/1000 HOME=$(getent passwd 1000 | cut -d: -f6); cd; timeout 60 podman unshare sh -c "id; cat /proc/self/uid_map; grep -E ^Cap /proc/self/status; env | grep -E ^_CONTAINERS; readlink /proc/self/ns/user /proc/self/ns/mnt; head -c 1500 /proc/self/mountinfo; cd ~/.local/share/containers/storage/overlay 2>/dev/null || cd ~; pwd; ls -lan | head -8; ls -lan */ 2>&1 | head -30; mkdir probe-a && echo MKDIR-PLAIN-OK; unshare -m sh -c \"grep -E ^Cap /proc/self/status; readlink /proc/self/ns/mnt; mount --make-rslave / ; mount --bind . . && echo BIND-OK; mkdir ./.pivot_probe && echo MKDIR-BIND-OK; ls -ld . ./.pivot_probe\"; rm -rf probe-a .pivot_probe"' > /tmp/rl-probe.out 2>&1
  up rl-probe.log /tmp/rl-probe.out; echo "PROBE rootless-mkdir $(grep -c -E 'MKDIR-PLAIN-OK|MKDIR-BIND-OK' /tmp/rl-probe.out) $(grep -E 'Permission|denied|not permitted' /tmp/rl-probe.out | head -c 200 | tr '\n' ' ')"
fi
fi
# ---- docker.io (dockerd + containerd + runc), opt-in (--phase docker): host networking only, no bridge/iptables
case " @PHASE@ " in *" docker "*)
mkdir -p /etc/docker
cat > /etc/docker/daemon.json <<'EOF'
{"bridge": "none", "iptables": false, "ip6tables": false, "ip-forward": false, "ip-masq": false,
 "exec-opts": ["native.cgroupdriver=cgroupfs"], "storage-driver": "overlay2", "log-driver": "json-file"}
EOF
printf '#!/bin/sh\nexit 101\n' > /usr/sbin/policy-rc.d; chmod 755 /usr/sbin/policy-rc.d   # no service start from postinst
echo 'Acquire::http::Proxy "@HOST@/";' > /etc/apt/apt.conf.d/99probe-proxy
apt-get install -y --no-install-recommends docker.io docker-cli > /tmp/dk-i.out 2>&1; echo "PROBE docker-install rc=$? $(dpkg-query -W -f '${Version} ' docker.io docker-cli containerd runc 2>/dev/null)"; up docker-install.log /tmp/dk-i.out
rm -f /etc/apt/apt.conf.d/99probe-proxy /usr/sbin/policy-rc.d
dk() { timeout -k 5 300 docker "$@"; }
dockerd > /tmp/dockerd.log 2>&1 &
i=0; while ! docker version > /dev/null 2>&1 && [ $i -lt 120 ]; do sleep 1; i=$((i+1)); done
docker info > /tmp/dk-info.out 2>&1; echo "PROBE docker-info rc=$? $(grep -E 'Server Version|Storage Driver|Cgroup Driver|Cgroup Version|Default Runtime' /tmp/dk-info.out | tr -s ' \n' ' ' | head -c 300)"
if [ $offline = 1 ]; then dk import /tmp/offline.tar $A; else dk pull -q $A; fi > /tmp/dk-pull.out 2>&1; echo "PROBE docker-pull rc=$? $(tail -c 120 /tmp/dk-pull.out | tr '\n' ' ')"
dk run --rm --network host $A sh -c 'echo docker-ok $(cat /etc/alpine-release) pid=$$ self=$(readlink /proc/self); cat /proc/self/cgroup' > /tmp/dk-run.out 2>&1; echo "PROBE docker-run rc=$? $(tr '\n' ' ' < /tmp/dk-run.out | head -c 300)"
dk run --rm --network host --security-opt seccomp=unconfined $A sh -c 'echo docker-unconfined-ok' > /tmp/dk-unc.out 2>&1; echo "PROBE docker-unconfined rc=$? $(tr '\n' ' ' < /tmp/dk-unc.out | head -c 200)"
dk run --rm --network host --memory 64m --pids-limit 30 $A sh -c 'cat /sys/fs/cgroup/memory.max /sys/fs/cgroup/pids.max' > /tmp/dk-lim.out 2>&1; echo "PROBE docker-limits rc=$? $(tr '\n' ' ' < /tmp/dk-lim.out | head -c 200)"
[ $offline = 1 ] || dk pull -q $N > /dev/null 2>&1; dk run -d --name dkweb --network host $N > /tmp/dk-web.out 2>&1; echo "PROBE docker-nginx-start rc=$? $(tail -c 80 /tmp/dk-web.out)"
i=0; while ! wget -q -t 1 -T 5 -O /tmp/dk-index.html http://127.0.0.1:80/ 2>/dev/null && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done
echo "PROBE docker-nginx $(grep -c '@WEB_TEXT@' /tmp/dk-index.html 2>/dev/null)"
{ timeout -k 2 30 docker ps -a; timeout -k 2 30 docker logs dkweb; } > /tmp/dk-diag.out 2>&1; up docker-diag.log /tmp/dk-diag.out; timeout -k 2 30 docker rm -f dkweb > /dev/null 2>&1
up dockerd.log /tmp/dockerd.log
;; esac
echo "PROBE storage $(du -sh /var/lib/containers 2>/dev/null | cut -f1)"
echo "CONTAINERS DONE"
'''
images = ' '.join('%s=%s' % (k, v) for k, v in IMG.items())
GUEST = (GUEST.replace('@PHASE@', ' '.join(options.phase.split(','))).replace('@PACKAGES@', PACKAGES).replace('@IMAGES@', images).replace('@ALPINE@', IMG['alpine'])
         .replace('@OFFLINE@', '01'[options.offline]).replace('@APT@', '-o Acquire::Check-Valid-Until=false' if options.offline else '').replace('@WEB_TEXT@', WEB_TEXT)
         .replace('@DEBIAN@', IMG['debian']).replace('@NGINX@', IMG['nginx']).replace('@PYTHON@', IMG['python']))
HOOK = 'set -e\nwget -q -O /run/probe.sh @HOST@/files/probe.sh\nsh /run/probe.sh\n'
refused, missing, gates = [], [], set()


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
        if name.startswith('/upload/') and re.fullmatch(r'[\w.-]+', name[8:]): (uploads / name[8:]).write_bytes(body); return self.reply(204)
        return self.reply(404)
    def do_GET(self):
        url = urllib.parse.urlsplit(self.path)
        host = url.hostname if url.scheme == 'http' else None
        if host is None or host.startswith('10.0.2.2'):
            here = 'http://10.0.2.2:%d' % options.port
            if url.path == '/hook.sh': return self.reply(200, HOOK.replace('@HOST@', here).encode(), 'text/plain')
            if url.path == '/files/probe.sh': return self.reply(200, GUEST.replace('@HOST@', here).encode(), 'text/plain')
            if url.path.startswith('/gate/'): return self.reply(200 if url.path[6:] in gates else 404)
            return self.reply(404)
        if host != 'deb.debian.org': refused.append(self.path); return self.reply(403)
        parts = [p for p in url.path.split('/') if p]
        if any(p in ('.', '..') or ':' in p or '\\' in p for p in parts): return self.reply(400)
        volatile = '/dists/' in url.path
        for root in (write_cache, read_cache):   # own downloads first, then the shared cache (never written)
            cache = root.joinpath(host, *parts)
            if cache.is_file() and (options.offline or not volatile or time.time() - cache.stat().st_mtime < 6 * 3600): return self.reply(200, cache.read_bytes())
        if options.offline: missing.append(url.path); return self.reply(404)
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
    vm = pkg_vm.Vm(work, work / 'stage.qcow2', options.qmp_port, tag='containers', accel='auto', smp=options.smp, memory=options.memory,
                   hook_port=options.port, net='user,id=network,hostfwd=tcp:127.0.0.1:%d-:80' % options.web_port)
    try:
        phases = set(options.phase.split(','))
        has = lambda ph: 'all' in phases or ph in phases
        if has('nginx'): vm.wait(r'PROBE web-ready', seconds=5400, fail=r'KERNEL_FAULT|\[64\] FAIL')
        page = WEB_TEXT.encode(); body = page if not has('nginx') else b''
        for attempt in range(20 if has('nginx') else 0):
            try:
                with socket.create_connection(('127.0.0.1', options.web_port), timeout=10) as s:
                    s.sendall(b'GET / HTTP/1.0\r\nHost: test\r\n\r\n'); chunks = []
                    while True:
                        c = s.recv(65536)
                        if not c: break
                        chunks.append(c)
                    body = b''.join(chunks)
                if page in body: break
            except OSError: pass
            time.sleep(1)
        print('PROBE host-nginx %s' % ('ok' if page in body else repr(body[:200])), flush=True)
        if page not in body: failures.append('host-nginx: the host could not fetch nginx\'s page through hostfwd')
        gates.add('web-checked')
        vm.wait(r'CONTAINERS DONE', seconds=3600, fail=r'KERNEL_FAULT|\[64\] FAIL')
        vm.exited(240); log = vm.text()
    finally:
        vm.close()
    probes = dict(re.findall(r'^PROBE (\S+) ?(.*)$', log, re.M))
    for name, line in probes.items(): print('PROBE', name, line[:900], flush=True)
    NGINX = ('nginx', 'host-nginx', 'pyhttp', 'pidns'); ROOTLESS = ('rootless',); COMMON = ('install', 'nexusd', 'testhook', 'info', 'pull')
    def in_phase(name):
        if options.offline and name in ('run-debian', 'python', 'pyhttp', 'pull-debian', 'pull-nginx', 'pull-python'): return False
        if name.startswith('docker'): return 'docker' in phases   # opt-in, not part of 'all'
        if 'all' in phases or name.startswith(COMMON): return True
        if name.startswith(NGINX): return 'nginx' in phases
        if name.startswith(ROOTLESS): return 'rootless' in phases
        return 'core' in phases
    def want(name, pattern, what):
        if not in_phase(name): return
        if not re.search(pattern, probes.get(name, '')): failures.append('%s: %s (%s)' % (name, probes.get(name, 'missing')[:300], what))
    want('install', r'^rc=0', 'apt-get install ' + PACKAGES)
    want('nexusd-cgroups', r'\.service', 'nexusd made system.slice/<unit> groups')
    want('testhook-cgroup', r'0::/system\.slice/test-hook\.service', 'the test hook runs in its unit\'s cgroup')
    want('info', r'^rc=0 cgroup=cgroupVersion:v2 manager=cgroupManager:cgroupfs driver=graphDriverName:overlay', 'podman info: cgroup v2, cgroupfs, overlay')
    for name in IMG: want('pull-' + name, r'^rc=0', 'pull ' + IMG[name])
    want('run-alpine', r'^rc=0 hello-alpine 3\.22', 'podman run alpine')
    want('exit-code', r'^rc=7$', 'the container\'s exit status')
    want('stdin', r'^rc=0 stdin-data$', 'run -i: stdin')
    want('env', r'^rc=0 hi /tmp 1234:5678$', '-e, -w, -u')
    want('run-debian', r'^rc=0 trixie .*cgroup.*mnt.*pid', 'debian:trixie with its namespaces')
    want('python', r'^rc=0 py 3\.13', 'python:3.13-alpine')
    want('detach', r'^rc=0 [0-9a-f]{12}', 'run -d')
    want('exec', r'^rc=0 exec-ok sh -c', 'podman exec')
    want('logs', r'^rc=0 lines=[1-9]', 'podman logs')
    want('stats', r'^rc=0 svc ', 'podman stats')
    want('stop', r'^rc=0', 'podman stop')
    want('restart', r'^3 exited 3', 'restart=on-failure:3')
    want('volume', r'^rc=0 persisted$', 'named volume')
    want('bind', r'^rc=0 host-file  ?host=from-container', 'bind mount')
    want('memory', r'^rc=137 67108864', '--memory 64m: OOM-killed inside its cgroup')
    want('pids', r'^rc=\d+ 20 ', '--pids-limit 20')
    want('cpus', r'^rc=0 50000 100000 .*nr_throttled [1-9]', '--cpus 0.5: cpu.max and throttling')
    want('pidns', r'^rc=0 pid=1 self=[2-9] one=sh .* n=[2-9] ', 'a container is pid 1 of its own pid namespace, /proc shows that namespace')
    want('pyhttp', r'^rc=0 ', 'a python http.server in a container answers on the host network')
    want('nginx-start', r'^rc=0', 'nginx detached')
    want('nginx-local', r'^[1-9]', 'nginx answers inside the guest')
    want('nginx-log', r'^[1-9]', 'nginx logged the requests')
    want('build', r'^rc=0', 'podman build')
    want('build-run', r'^rc=0 built hello-build', 'the built image runs')
    want('docker-install', r'^rc=0', 'apt-get install docker.io')
    want('docker-info', r'^rc=0 .*Storage Driver: overlay2.*Cgroup Driver: cgroupfs.*Cgroup Version: 2', 'docker info: overlay2, cgroupfs, cgroup v2')
    want('docker-pull', r'^rc=0', 'docker pull alpine by digest')
    want('docker-run', r'^rc=0 docker-ok 3\.22\S* pid=1 self=1 ', 'docker run alpine (runc, own pid namespace)')
    want('docker-limits', r'^rc=0 67108864 30', 'docker --memory/--pids-limit')
    want('docker-nginx', r'^1$', 'nginx under docker answers on the host network')
    if True:
        want('rootless-info', r'^rc=0 graphDriverName:overlay', 'rootless podman info')
        want('rootless-run', r'^rc=0 uid=0\(root\).*100000.*rootless-ok', 'rootless run (newuidmap, user-namespace overlay)')
    enosys = sorted(set(re.findall(r'ENOSYS syscall=(\S+)', log)))
    print('ENOSYS:', ' '.join(str(int(e, 16)) if e.startswith('0x') else e for e in enosys) or 'none', flush=True)
    faults = re.findall(r'.*USER_FAULT.*\n(?:.*(?:FAULT_IMAGE|CALLER_IMAGE).*\n)*', log)
    for f in faults[:8]: print('FAULT:', f.strip()[:800], flush=True)
    if 'KERNEL_FAULT' in log: failures.append('KERNEL_FAULT')
    print('refused:', refused[:5], 'not in the caches:' if missing else '', *missing[:20], flush=True)
finally:
    server.shutdown()
    for name in ('overlay.qcow2', 'stage.qcow2'): (work / name).unlink(missing_ok=True)
for f in failures: print('FAIL', f, flush=True)
print('RESULT', 'PASS' if not failures else 'FAIL', flush=True)
sys.exit(1 if failures else 0)
