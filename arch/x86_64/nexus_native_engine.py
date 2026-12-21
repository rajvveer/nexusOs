"""Disposable Docker Engine check on the native NexusOS kernel, no companion or NIC."""
from pathlib import Path
import importlib.util
import hashlib
import os
import subprocess
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent

CHECK = b"""#!/bin/sh
set -e
export PATH=/bin HOME=/root DOCKER_HOST=unix:///run/docker.sock
base=/sys/fs/cgroup/devices
busybox grep -q '^devices' /proc/cgroups
busybox mkdir "$base/guest"
echo a > "$base/guest/devices.deny"
echo 'c 1:3 rw' > "$base/guest/devices.allow"
busybox mkdir "$base/guest/sub"
echo 0 > "$base/guest/sub/cgroup.procs"
busybox grep -qx '1:devices:/guest/sub' /proc/self/cgroup
busybox grep -qx 'c 1:3 rw' "$base/guest/sub/devices.list"
echo ok >/dev/null
if ( echo fail >/dev/zero ); then exit 11; fi
if echo 'c 1:5 r' > "$base/guest/sub/devices.allow"; then exit 12; fi
if busybox rmdir "$base/guest/sub"; then exit 13; fi
if echo 'c 1:x r' > "$base/guest/sub/devices.allow"; then exit 14; fi
echo 0 > "$base/cgroup.procs"
busybox rmdir "$base/guest/sub" "$base/guest"
echo DEVICES_TEST_PASS
dockerd --storage-driver=vfs --iptables=false --ip6tables=false --ip-forward=false --ip-masq=false --bridge=none --group=root --host=unix:///run/docker.sock &
daemon=$!
for tick in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
    kill -0 "$daemon"
    if docker info >/dev/null 2>&1; then break; fi
    busybox sleep 2
done
docker version
docker info
docker ps -a
docker images
docker volume create data
docker volume inspect data
docker volume rm data
echo NATIVE_VOLUME_PASS
busybox tar cf /tmp/busy.tar /bin/busybox /workspace
docker import -c 'WORKDIR /workspace' -c 'CMD ["/bin/busybox","sh"]' /tmp/busy.tar local/nexus-project:latest
docker image inspect local/nexus-project:latest
docker create --pull never --network none --name hello local/nexus-project:latest /bin/busybox echo hello
docker inspect --format '{{.State.Status}}' hello | busybox grep -x created
docker export -o /tmp/export.tar hello
busybox tar tf /tmp/export.tar | busybox grep -x bin/busybox
docker rm hello
docker save -o /tmp/saved.tar local/nexus-project:latest
docker rmi local/nexus-project:latest
docker load -i /tmp/saved.tar
docker image inspect local/nexus-project:latest >/dev/null
docker rmi local/nexus-project:latest
echo NATIVE_ROUNDTRIP_PASS
echo NATIVE_IMAGE_PASS
kill -TERM "$daemon"
wait "$daemon"
echo NATIVE_ENGINE_PASS
"""


def module(name):
    spec = importlib.util.spec_from_file_location(name, HERE / (name + '.py'))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def guest(build, asset, work, files):
    spec = importlib.util.spec_from_file_location('native_ext4', HERE.parents[1] / 'userland/ext4lib.py')
    ext4 = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(ext4)
    disk = work / 'native.img'
    ext4.mkfs(str(disk), size_bytes=(1280 if files else 560) << 20)
    fs = ext4.Writer(str(disk))

    def put(name, data, mode=0o755):
        source = work / 'payload'
        source.write_bytes(data)
        fs.put_file(str(source), '/' + name, mode=mode)

    try:
        with tarfile.open(asset('docker.tgz')) as archive:
            for entry in archive:
                if entry.isfile():
                    put('bin/' + Path(entry.name).name, archive.extractfile(entry).read())
        with tarfile.open(asset('busybox-static.apk'), ignore_zeros=True) as archive:
            shell = archive.extractfile('bin/busybox.static').read()
            put('bin/sh', shell)
            put('bin/busybox', shell)
        for folder in ('etc/docker', 'root', 'tmp', 'home/nexus', 'var/lib/docker', 'run', 'var/run', 'dev/pts'):
            fs.ensure_dir(folder.split('/'))
        fs.ensure_dir(['workspace'])
        expected = {}
        total = 0
        for name, path in files.items():
            if path.is_symlink() or not path.is_file():
                raise ValueError('Project changed before staging')
            with path.open('rb') as stream:
                data = stream.read((64 << 20) - total + 1)
            total += len(data)
            if total > 64 << 20:
                raise ValueError('Project exceeds 64 MiB')
            expected['workspace/' + name] = hashlib.sha256(data).digest()
            put('workspace/' + name, data, 0o644)
        put('etc/passwd', b'root:x:0:0:root:/root:/bin/sh\n')
        put('etc/group', b'root:x:0:\n')
        put('nexus/init-as-root', b'1')
        runtime = build.OUT / 'chrome-root/usr/lib/x86_64-linux-gnu'
        put('lib64/ld-linux-x86-64.so.2', (runtime / 'ld-linux-x86-64.so.2').read_bytes())
        put('lib/x86_64-linux-gnu/libc.so.6', (runtime / 'libc.so.6').read_bytes())
        source = HERE / 'nexus_native_init.c'
        init = work / 'init.elf'
        subprocess.run([build.compiler(), 'cc', '-target', 'x86_64-linux-gnu.2.41', '-O2', source, '-o', init], check=True)
        put('sbin/init', init.read_bytes())
        put('tmp/check', CHECK)
    finally:
        fs.close()
    return disk, ext4, expected


def publish(work, disk, ext4, expected, destination):
    volume = ext4.Ext4(str(disk))
    try:
        number = volume.lookup('/tmp/saved.tar')
        if number is None:
            raise ValueError('Guest did not save a Docker archive')
        inode = volume.read_inode(number)
        if (inode.mode & ext4.S_IFMT) != ext4.S_IFREG or not 0 < inode.size <= 128 << 20:
            raise ValueError('Unexpected Docker archive type or size')
        data = volume.read_file(inode)
    finally:
        volume.close()
    staged = work / 'saved.tar'
    staged.write_bytes(data)
    tree = module('nexus_rootfs').flatten(staged)
    for path, digest in expected.items():
        if path not in tree or hashlib.sha256(tree[path]).digest() != digest:
            raise ValueError('Archive payload mismatch for ' + path)
    if not tree.get('bin/busybox'):
        raise ValueError('Missing BusyBox')
    # Exclusive create protects existing archives even if another writer raced us.
    with destination.open('xb') as out:
        out.write(data)
        out.flush()
        os.fsync(out.fileno())
    print('Saved', destination, 'SHA-256', hashlib.sha256(data).hexdigest())


def verify(build, asset, tcg, kernel=None, project=None, destination=None):
    files = {}
    if project is not None:
        if not project.is_dir() or destination is None or destination.suffix.lower() != '.tar':
            raise ValueError('Use a project directory and a new .tar destination')
        if destination.exists() or destination.is_symlink() or not destination.parent.is_dir():
            raise ValueError('Choose a new output file in an existing folder')
        files = module('nexus_preview').project_files(project)
        rootfs = module('nexus_rootfs')
        for name in files:
            rootfs.normalized('workspace/' + name)
        print('Staging', len(files), 'project files in /workspace', flush=True)
    kernel = kernel or build.OUT / 'nexus64.img'
    if not kernel.is_file():
        raise FileNotFoundError('Build the x64 kernel first')
    with tempfile.TemporaryDirectory(prefix='nexus-native-docker-') as folder:
        work = Path(folder)
        disk, ext4, expected = guest(build, asset, work, files)
        log = work / 'serial.log'
        cmd = [build.QEMU, *build.desktop_cpu_options(tcg), '-m', '2500', '-smp', '2',
               '-drive', 'file=' + str(kernel).replace(',', ',,') + ',format=raw,if=floppy,readonly=on',
               '-drive', 'file=' + str(disk).replace(',', ',,') + ',format=raw,if=ide',
               '-boot', 'a', '-display', 'none', '-nic', 'none', '-device', 'virtio-vga', '-vga', 'none',
               '-serial', f'file:{log}', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
        try:
            code = subprocess.run(cmd, timeout=480 if tcg else 240).returncode
        except subprocess.TimeoutExpired:
            if log.is_file():
                print(log.read_text(errors='replace')[-4000:], flush=True)
            raise
        output = log.read_text(errors='replace') if log.is_file() else ''
        for line in output.splitlines():
            if line.endswith('_PASS') or line.startswith(('Server: Docker', ' Version:', 'Loaded image:')):
                print(line.strip())
        for marker in ('PROC_TREE_PASS', 'FIFO_PATH_PASS', 'SUBREAPER_PASS', 'CGROUP_PRIVILEGES_PASS',
                       'PRIVATE_MOUNTS_PASS', 'DEVICES_TEST_PASS', 'Server: Docker Engine',
                       'NATIVE_VOLUME_PASS', 'NATIVE_IMAGE_PASS', 'NATIVE_ROUNDTRIP_PASS',
                       'Daemon shutdown complete', 'NATIVE_ENGINE_PASS', 'native init session exited cleanly'):
            if marker not in output:
                print(output[-5000:], flush=True)
                raise RuntimeError('Native Docker check missing ' + marker)
        if code != 33 or 'KERNEL_FAULT' in output or 'USER_FAULT' in output:
            raise RuntimeError('Native Docker guest did not exit cleanly')
        if destination is not None:
            publish(work, disk, ext4, expected, destination)
        print('PASS native NexusOS devices controller, Docker API, volumes, image import and container creation')
    return 0
