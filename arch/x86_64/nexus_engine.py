"""Docker Engine in a Linux companion VM with optional persistent storage."""
import argparse
import contextlib
import hashlib
import io
import importlib.util
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile
import urllib.request

HERE = Path(__file__).resolve().parent
ALPINE = 'https://dl-cdn.alpinelinux.org/alpine/v3.22/main/x86_64/'
ASSETS = {
    'docker-compose': ('https://github.com/docker/compose/releases/download/v2.40.3/docker-compose-linux-x86_64',
                       'dba9d98e1ba5bfe11d88c99b9bd32fc4a0624a30fafe68eea34d61a3e42fd372'),
    'docker-buildx': ('https://github.com/docker/buildx/releases/download/v0.29.1/buildx-v0.29.1.linux-amd64',
                      '7d2d7d6d4680aa349614965aaa33ccec43f1a9a21e908a5ce4cb6adfa5ad5141'),
    'linux-virt.apk': (ALPINE+'linux-virt-6.12.121-r0.apk', '9fb55796e55bf43b9e25be9a30dc91c44b99b9a5242f7a69cfa9fad318653257'),
    'busybox-static.apk': (ALPINE+'busybox-static-1.37.0-r21.apk', 'e2a8dd5f0d83411b35cb0d6940e160d43060e8687379757ef9f7ad610955f99b'),
    'docker.tgz': ('https://download.docker.com/linux/static/stable/x86_64/docker-28.5.2.tgz',
                   'ea90cfd12e1eeb12aa1c971741adb8bd4ed88e2a574eaac13f5029a1dbc6300d')
}


def asset(name):
    url, digest = ASSETS[name]
    root = Path(os.environ.get('NEXUS_ENGINE_CACHE', HERE / 'out' / 'engine-cache'))
    root.mkdir(parents=True, exist_ok=True)
    path = root / name
    if not path.exists():
        print('Fetching', url, flush=True)
        with urllib.request.urlopen(url, timeout=150) as src:
            data = src.read(100 << 20)
        if hashlib.sha256(data).hexdigest() != digest:
            raise ValueError('Unexpected download digest for ' + name)
        with tempfile.NamedTemporaryFile(dir=root, delete=False) as f:
            f.write(data)
        os.replace(f.name, path)
    with path.open('rb') as f:
        if hashlib.file_digest(f, 'sha256').hexdigest() != digest:
            raise ValueError('Invalid cached asset ' + str(path))
    return path


def plugin_files():
    return {'usr/local/lib/docker/cli-plugins/' + name: asset(name)
            for name in ('docker-compose', 'docker-buildx')}


def client():
    archive = asset('docker.tgz')
    with tarfile.open(archive) as tar:
        data = tar.extractfile('docker/docker').read()
    exe = archive.with_name('docker-linux')
    if not exe.is_file() or exe.read_bytes() != data:
        with tempfile.NamedTemporaryFile(dir=exe.parent, delete=False) as f:
            f.write(data)
        os.replace(f.name, exe)
    return exe


class Initramfs:
    def __init__(self, stream):
        self.f = stream
        self.names = set()

    def add(self, path, data=b'', mode=0o100755, device=(0, 0)):
        parent = path.rpartition('/')[0]
        if parent and parent not in self.names:
            self.add(parent, mode=0o40755)
        if path in self.names:
            raise ValueError('Duplicate path ' + path)
        self.names.add(path)
        name = path.encode('utf-8') + b'\0'
        fields = (len(self.names), mode, 0, 0, 1, 0, len(data), 0, 0, *device, len(name), 0)
        self.f.write(b'070701' + ''.join('%08x' % v for v in fields).encode() + name)
        self.f.write(bytes(-self.f.tell() % 4))
        self.f.write(data)
        self.f.write(bytes(-self.f.tell() % 4))


INIT = r"""#!/bin/busybox sh
export PATH=/bin:/usr/bin:/sbin:/usr/sbin
/bin/busybox --install -s /bin
mount -t devtmpfs devtmpfs /dev
exec </dev/console >/dev/console 2>&1
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mkdir -p /dev/pts /dev/shm /sys/fs/cgroup /var/lib /root /etc/docker /usr/bin /usr/sbin /sbin /tmp /run /var/run /project
mount -t devpts devpts /dev/pts
mount -t tmpfs tmpfs /dev/shm
mount -t cgroup2 cgroup2 /sys/fs/cgroup
echo 'root:x:0:0:root:/root:/bin/sh' >/etc/passwd
echo 'root:x:0:' >/etc/group
echo '127.0.0.1 localhost' >/etc/hosts
ip link set lo up
for k in /modules/*.ko; do [ -f "$k" ] && insmod "$k"; done
if [ -e /persistent ]; then
    mkdir -p /var/lib/docker
    for tick in 1 2 3 4 5; do [ -b /dev/vda ] && break; sleep 1; done
    mount -t ext4 /dev/vda /var/lib/docker || { echo NEXUS_STORE_FAILED; poweroff -f; }
    echo NEXUS_STORE_MOUNTED
fi
if [ -e /online ]; then
    ip link set eth0 up
    ip addr add 10.0.2.15/24 dev eth0
    ip route add default via 10.0.2.2
    echo 'nameserver 10.0.2.3' >/etc/resolv.conf
fi
ln -s /proc/self/fd /dev/fd
export HOME=/root DOCKER_HOST=unix:///run/docker.sock
set --
if [ -f /tls/ca.pem ]; then
    set -- --host=tcp://10.0.2.15:2376 --tlsverify --tlscacert=/tls/ca.pem --tlscert=/tls/cert.pem --tlskey=/tls/key.pem
fi
dockerd "$@" --host=unix:///run/docker.sock --storage-driver=vfs --iptables=false --ip6tables=false --ip-forward=false --ip-masq=false --bridge=none --group=root >/run/docker.log 2>&1 &
daemon=$!
i=0
while ! docker info >/dev/null 2>&1; do
    i=$((i+1))
    if ! kill -0 "$daemon" || [ "$i" -gt 60 ]; then cat /run/docker.log; poweroff -f; fi
    sleep 1
done
docker version
docker image inspect nexus-local:latest >/dev/null 2>&1 || docker import /busybox.tar nexus-local:latest || { cat /run/docker.log; poweroff -f; }
cd /project
if [ -e /persistent ]; then echo 'Persistent Docker data. Use exit for clean shutdown.'
else echo 'Disposable Docker data. Type exit to shut down.'; fi
if [ -e /tls/ca.pem ]; then
    echo NEXUS_ENGINE_READY
    if [ -e /persistent ]; then
        stty -icanon -echo min 1 time 0
        dd of=/dev/null bs=1 count=1 2>/dev/null
    else
        wait "$daemon"
        poweroff -f
    fi
elif [ -e /verify ]; then
    if [ -e /persistent ]; then
        if docker volume inspect nexus-probe >/dev/null 2>&1; then
            docker run --rm --network none -v nexus-probe:/data nexus-local /bin/busybox grep -x kept /data/note && echo NEXUS_VOLUME_RESTORED
        else
            docker run --rm --network none -v nexus-probe:/data nexus-local /bin/busybox sh -c 'echo kept >/data/note' && echo NEXUS_VOLUME_CREATED
        fi
    fi
    if [ -x /usr/local/lib/docker/cli-plugins/docker-compose ]; then
        mkdir /tmp/probe
        cd /tmp/probe
        printf 'services:\n  fixture:\n    image: nexus-local\n    network_mode: none\n    command: ["/bin/busybox","echo","NEXUS_COMPOSE_OK"]\n' >compose.yaml
        printf 'FROM scratch\nCOPY compose.yaml /fixture.yaml\n' >Dockerfile
        docker compose version && docker compose run --rm fixture &&
            docker buildx version && docker buildx build --network=none --load -t nexus-build . &&
            docker image inspect nexus-build >/dev/null || { cat /run/docker.log; poweroff -f; }
        echo NEXUS_PLUGINS_PASS
    fi
    if docker run --rm --network=none nexus-local /bin/busybox echo NEXUS_CONTAINER_OK &&
       docker ps -a && docker volume create smoke && docker volume rm smoke; then
        echo NEXUS_DOCKER_PASS
    else
        cat /run/docker.log
    fi
else
    setsid cttyhack sh -i
fi
kill -TERM "$daemon"
wait "$daemon"
if [ -e /persistent ]; then
    sync
    umount /var/lib/docker && echo NEXUS_STORE_CLOSED
fi
poweroff -f
"""


def store_drive(name):
    if not name:
        return []
    def load(path):
        spec = importlib.util.spec_from_file_location(path.stem, path)
        value = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(value)
        return value
    workspace = load(HERE / 'nexus_workspace.py')
    root = (load(HERE / 'nexus_paths.py').data() / 'engines').resolve()
    root.mkdir(parents=True, exist_ok=True)
    folder = root / workspace.label(name)
    disk = folder / 'docker.ext4'
    if not os.path.lexists(folder):
        with tempfile.TemporaryDirectory(prefix='.creating-', dir=root) as tmp:
            ready = Path(tmp) / 'new'
            ready.mkdir(mode=0o700)
            load(HERE.parents[1] / 'userland/ext4lib.py').mkfs(
                ready / disk.name, base=0, size_bytes=4 << 30, label=b'nexus-docker')
            ready.rename(folder)
    workspace.independent(folder, directory=True)
    workspace.independent(disk)
    if disk.stat().st_size != 4 << 30:
        raise ValueError('Unexpected Docker disk size')
    print('Persistent Docker data:', disk, flush=True)
    return ['-drive', 'format=raw,if=virtio,file=' + str(disk).replace(',', ',,')]


def image(work, verify=False, network=False, files=None, tls=None, plugins=False, persistent=False):
    kernel, initrd = work / 'vmlinuz', work / 'initrd'
    with tarfile.open(asset('busybox-static.apk'), ignore_zeros=True) as tar:
        busybox = tar.extractfile('bin/busybox.static').read()
    with initrd.open('wb') as f:
        root = Initramfs(f)
        root.add('dev/console', mode=0o20600, device=(5, 1))
        for path in ['proc', 'sys', 'modules']:
            root.add(path, mode=0o40755)
        root.add('init', b'''#!/bin/busybox sh
/bin/busybox mkdir /rootfs
/bin/busybox mount -t tmpfs -o size=2048m tmpfs /rootfs || exit 1
for f in /*; do
    [ "$f" = /rootfs ] || /bin/busybox cp -a "$f" /rootfs/
done
exec /bin/busybox switch_root /rootfs /start
''')
        root.add('start', INIT.encode())
        root.add('bin/busybox', busybox)
        box = io.BytesIO()
        with tarfile.open(fileobj=box, mode='w') as tar:
            for name in ['bin/busybox', 'bin/sh']:
                obj = tarfile.TarInfo(name)
                obj.mode, obj.size = 0o755, len(busybox)
                tar.addfile(obj, io.BytesIO(busybox))
        root.add('busybox.tar', box.getvalue())
        with tarfile.open(asset('docker.tgz')) as tar:
            for entry in tar:
                if entry.isfile():
                    root.add('bin/' + Path(entry.name).name, tar.extractfile(entry).read())
        with tarfile.open(asset('linux-virt.apk'), ignore_zeros=True) as tar:
            kernel.write_bytes(tar.extractfile('boot/vmlinuz-virt').read())
            if persistent:
                import gzip
                root.add('persistent')
                for index, module in enumerate(('virtio_blk', 'crc32c_generic', 'crc16', 'mbcache', 'jbd2', 'ext4')):
                    item = next(i for i in tar if i.name.endswith('/' + module + '.ko.gz'))
                    root.add('modules/%d-%s.ko' % (index, module), gzip.decompress(tar.extractfile(item).read()))
            if network:
                root.add('online')
                import gzip
                net = next(i for i in tar if i.name.endswith('/e1000.ko.gz'))
                root.add('modules/e1000.ko', gzip.decompress(tar.extractfile(net).read()))
        if plugins:
            for name, path in plugin_files().items():
                root.add(name, path.read_bytes())
        if tls:
            for name, data in tls.items():
                root.add('tls/' + name, data, mode=0o100600)
        if network:
            import ssl
            certificates = ssl.create_default_context().get_ca_certs(binary_form=True)
            if certificates:
                bundle = ''.join(ssl.DER_cert_to_PEM_cert(item) for item in certificates)
                root.add('etc/ssl/certs/ca-certificates.crt', bundle.encode(), mode=0o100644)
        if verify:
            root.add('verify')
        if files:
            for name, source in files.items():
                root.add('project/' + name, source.read_bytes(), mode=0o100644)
        root.add('TRAILER!!!', mode=0)
    return kernel, initrd


def main(build, argv):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--native', action='store_true', help='verify Docker on the NexusOS kernel in a disposable offline VM')
    parser.add_argument('--save', type=Path, help='save a new Docker tar from a native BusyBox project')
    parser.add_argument('--kernel', type=Path, help='alternate native NexusOS boot image for verification')
    parser.add_argument('--plugins', action='store_true', help='include Compose and Buildx')
    parser.add_argument('--verify', action='store_true')
    parser.add_argument('--network', action='store_true')
    parser.add_argument('--project', type=Path)
    parser.add_argument('--store', help='keep Docker images, containers and volumes in a named ext4 disk')
    parser.add_argument('--tcg', action='store_true')
    args = parser.parse_args(argv)
    if args.native:
        if bool(args.project) != bool(args.save):
            parser.error('Native project packaging needs both --project DIR and --save NEW.tar')
        if args.network or args.plugins or args.store:
            parser.error('Native verification uses an offline, disposable disk without plugins')
        spec = importlib.util.spec_from_file_location('native_engine', HERE / 'nexus_native_engine.py')
        native = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(native)
        return native.verify(build, asset, args.tcg, args.kernel, args.project, args.save)
    if args.save:
        parser.error('--save requires --native')
    if args.kernel:
        parser.error('--kernel requires --native')
    if args.store and args.verify:
        parser.error('Verification uses a temporary engine only')
    files = None
    if args.project:
        spec = importlib.util.spec_from_file_location('engine_project', HERE / 'nexus_preview.py')
        preview = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(preview)
        files = preview.project_files(args.project)
    with tempfile.TemporaryDirectory(prefix='nexus-engine-') as folder:
        kernel, initrd = image(Path(folder), args.verify, args.network, files, plugins=args.plugins, persistent=bool(args.store))
        cmd = [build.QEMU, *build.desktop_cpu_options(args.tcg), '-m', '3072', '-smp', '2',
               '-kernel', kernel, '-initrd', initrd, '-append', 'console=ttyS0 quiet panic=1 random.trust_cpu=on',
               '-nic', 'user,model=e1000' if args.network else 'none', '-display', 'none',
               '-monitor', 'none', '-serial', 'stdio', '-no-reboot']
        cmd.extend(store_drive(args.store))
        if not args.verify:
            return subprocess.call(cmd)
        result = subprocess.run(cmd, capture_output=True, timeout=200)
        print((result.stdout + result.stderr).decode(errors='replace'))
        if args.plugins and (b'NEXUS_PLUGINS_PASS' not in result.stdout or b'NEXUS_COMPOSE_OK' not in result.stdout):
            return 1
        return 0 if result.returncode == 0 and b'NEXUS_DOCKER_PASS' in result.stdout else 1


def credentials():
    """One CA per pair of disposable VMs. Only the peer-specific keys enter each VM."""
    import datetime
    import ipaddress
    try:
        from cryptography import x509
        from cryptography.hazmat.primitives import hashes, serialization
        from cryptography.hazmat.primitives.asymmetric import ec
    except ModuleNotFoundError as exc:
        raise RuntimeError('--engine requires Python cryptography') from exc
    now = datetime.datetime.now(datetime.timezone.utc)
    pem = serialization.Encoding.PEM
    authority = x509.Name([x509.NameAttribute(x509.NameOID.COMMON_NAME, 'NexusOS temporary CA')])
    signer = ec.generate_private_key(ec.SECP256R1())

    def issue(name, key):
        who = x509.Name([x509.NameAttribute(x509.NameOID.COMMON_NAME, name)])
        cert = (x509.CertificateBuilder().subject_name(who if key != signer else authority)
                .issuer_name(authority).public_key(key.public_key()).serial_number(x509.random_serial_number())
                .not_valid_before(now - datetime.timedelta(days=1)).not_valid_after(now + datetime.timedelta(days=2))
                .add_extension(x509.BasicConstraints(ca=key == signer, path_length=None), critical=True))
        if name == 'server':
            cert = cert.add_extension(x509.SubjectAlternativeName([x509.IPAddress(ipaddress.ip_address('10.0.2.2'))]), False)
        if key != signer:
            role = x509.ExtendedKeyUsageOID.SERVER_AUTH if name == 'server' else x509.ExtendedKeyUsageOID.CLIENT_AUTH
            cert = cert.add_extension(x509.ExtendedKeyUsage([role]), False)
        return cert.sign(signer, hashes.SHA256()).public_bytes(pem)

    ca = issue('ca', signer)

    def pair(name):
        key = ec.generate_private_key(ec.SECP256R1())
        secret = key.private_bytes(pem, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
        return {'ca.pem': ca, 'cert.pem': issue(name, key), 'key.pem': secret}

    return pair('server'), pair('client')


@contextlib.contextmanager
def companion(build, files=None, store=None):
    import socket
    import time
    server, guest = credentials()
    with tempfile.TemporaryDirectory(prefix='nexus-pair-') as tmp:
        work = Path(tmp)
        kernel, initrd = image(work, network=True, files=files, tls=server, persistent=bool(store))
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        log = work / 'daemon.log'
        cmd = [build.QEMU, *build.desktop_cpu_options(), '-m', '3072', '-smp', '2', '-kernel', kernel,
               '-initrd', initrd, '-append', 'console=ttyS0 quiet panic=1 random.trust_cpu=on',
               '-nic', f'user,model=e1000,hostfwd=tcp:127.0.0.1:{port}-:2376', '-display', 'none',
               '-monitor', 'none', '-serial', 'stdio', '-no-reboot']
        cmd.extend(store_drive(store))
        with log.open('wb') as output:
            vm = subprocess.Popen(cmd, stdin=subprocess.PIPE if store else subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT)
            try:
                deadline = time.monotonic() + 120
                while b'NEXUS_ENGINE_READY' not in log.read_bytes():
                    if vm.poll() is not None or time.monotonic() > deadline:
                        raise RuntimeError('Docker VM failed to start\n' + log.read_text(errors='replace')[-2000:])
                    time.sleep(.25)
                runtime = {'nexus/docker/' + k: v for k, v in guest.items()}
                runtime['usr/bin/docker-cli'] = client()
                runtime['usr/bin/docker'] = (
                    f'#!/bin/sh\nexport DOCKER_HOST=tcp://10.0.2.2:{port}\n'
                    'export DOCKER_TLS_VERIFY=1 DOCKER_CERT_PATH=/nexus/docker\n'
                    'exec /usr/bin/docker-cli "$@"\n').encode()
                yield runtime
            finally:
                if store and vm.poll() is None:
                    try:
                        vm.communicate(input=b'QQ', timeout=45)
                    except subprocess.TimeoutExpired:
                        vm.terminate()
                        vm.wait(timeout=10)
                        raise RuntimeError('Docker shutdown timed out. Check the store before reuse.')
                    if b'NEXUS_STORE_CLOSED' not in log.read_bytes():
                        raise RuntimeError('Docker did not confirm a clean unmount')
                elif vm.poll() is None:
                    vm.terminate()
                vm.wait(timeout=10)
