"""Test the native HTTPS client and optional official Docker CLI with a disposable VM."""
import argparse
import base64
import contextlib
import datetime
import http.server
import ipaddress
from pathlib import Path
import re
import ssl
import subprocess
import sys
import tempfile
import tarfile
import threading

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'arch/x86_64'), str(ROOT / 'userland')]
import build
import ext4lib
import nexus_engine


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        print(args[1:])

    def authorized(self):
        if self.path != '/dav/one%20%231.bin':
            self.send_error(404)
            return False
        if self.headers.get('Authorization') != 'Basic ' + base64.b64encode(b'fixture:local-only').decode():
            self.send_error(401)
            return False
        return True

    def do_PUT(self):
        if self.authorized():
            data = self.rfile.read(int(self.headers['Content-Length']))
            assert self.headers['If-None-Match'] == '*'
            if hasattr(self.server, 'payload'):
                self.send_error(412)
                return
            self.server.payload = data
            self.send_response(201)
            self.send_header("Content-Length", "0")
            self.end_headers()

    def do_GET(self):
        if self.authorized():
            self.send_response(200)
            self.send_header('Content-Length', str(len(self.server.payload)))
            self.end_headers()
            self.wfile.write(self.server.payload)


@contextlib.contextmanager
def service(folder):
    cert, keyfile = folder / 'ca.pem', folder / 'key.pem'
    key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    subject = x509.Name([x509.NameAttribute(x509.NameOID.COMMON_NAME, 'Nexus test')])
    now = datetime.datetime.now(datetime.timezone.utc)
    certificate = (x509.CertificateBuilder().subject_name(subject).issuer_name(subject)
                   .public_key(key.public_key()).serial_number(x509.random_serial_number())
                   .not_valid_before(now - datetime.timedelta(days=5)).not_valid_after(now + datetime.timedelta(days=5))
                   .add_extension(x509.SubjectAlternativeName([x509.IPAddress(ipaddress.ip_address('10.0.2.2'))]), False)
                   .add_extension(x509.BasicConstraints(ca=True, path_length=None), True)
                   .sign(key, hashes.SHA256()))
    cert.write_bytes(certificate.public_bytes(serialization.Encoding.PEM))
    keyfile.write_bytes(key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                           serialization.NoEncryption()))
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, keyfile)
    with http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        server.socket = ctx.wrap_socket(server.socket, server_side=True)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield server
        finally:
            server.shutdown()
            thread.join()


def libraries():
    runtime = build.OUT / 'chrome-root/usr/lib/x86_64-linux-gnu'
    pending = ['libcurl-gnutls.so.4', 'libc.so.6']
    files = {'lib64/ld-linux-x86-64.so.2': runtime / 'ld-linux-x86-64.so.2'}
    while pending:
        soname = pending.pop()
        name = 'lib/x86_64-linux-gnu/' + soname
        if name in files or soname.startswith('ld-linux'):
            continue
        path = runtime / soname
        if not path.exists():
            path = next(runtime.glob(soname + '.*'), None)
            if path is None:
                raise FileNotFoundError(soname)
        files[name] = path
        tree = subprocess.check_output([ROOT / 'tools/i686-elf/bin/i686-elf-readelf.exe', '-d', path], text=True)
        pending.extend(re.findall(r'Shared library: \[(.*?)\]', tree))
    return files


def run(work, docker, pair=None, plugins=False):
    disk, serial, init = work / 'cloud.img', work / 'serial.log', work / 'cloud.elf'
    files = libraries()
    if plugins:
        files.update(nexus_engine.plugin_files())
    if pair:
        with tarfile.open(nexus_engine.asset('busybox-static.apk'), ignore_zeros=True) as archive:
            pair['bin/sh'] = archive.extractfile('bin/busybox.static').read()
        for dest, blob in pair.items():
            if isinstance(blob, bytes):
                host = work / dest.replace('/', '_')
                host.write_bytes(blob)
                files[dest] = host
            else:
                files[dest] = blob
    elif docker:
        files['usr/bin/docker'] = nexus_engine.client()
    with service(work) as server:
        url = 'https://10.0.2.2:%s/dav/' % server.server_port
        subprocess.run([build.compiler(), 'cc', '-target', 'x86_64-linux-gnu.2.41', '-O2', '-Wall', '-Wextra', '-Werror',
                        *(['-DTEST_PLUGINS'] if plugins else []),
                        *(['-DTEST_DOCKER'] if docker else []), *(['-DTEST_ENGINE'] if pair else []), '-DBASE_URL="' + url + '"',
                        ROOT / 'tests/cloud_guest.c', '-o', init], check=True)
        ext4lib.mkfs(str(disk), size_bytes=(384 if plugins else 192) << 20)
        fs = ext4lib.Writer(str(disk))
        try:
            for dest, source in {**files, 'sbin/init': init, 'ca.pem': work / 'ca.pem'}.items():
                fs.put_file(str(source), '/' + dest, mode=0o755)
            fs.ensure_dir(['tmp'], mode=0o1777)
            fs.ensure_dir(['home','nexus'])
        finally:
            fs.close()
        cmd = [build.QEMU, *build.desktop_cpu_options(), '-m', '1536', '-smp', '2',
               '-drive', f'file={build.OUT / "nexus64.img"},format=raw,if=floppy,readonly=on',
               '-drive', f'file={disk},format=raw,if=ide', '-boot', 'a', '-display', 'none',
               '-vga', 'none', '-device', 'virtio-vga', '-serial', f'file:{serial}',
               '-netdev', 'user,id=network', '-device', 'rtl8139,netdev=network',
               '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
        try:
            result = subprocess.run(cmd, timeout=90)
        finally:
            log = serial.read_text(errors='replace')
            print('\n'.join(line for line in log.splitlines() if any(key in line for key in
                  ['DAV ', 'REMOTE', 'DOCKER', 'Docker version', 'Compose version', 'buildx', 'PLUGINS', 'Assertion', 'panic', 'FAULT'])))
        assert result.returncode == 33 and 'NEXUS DAV PASS' in log and 'KERNEL_FAULT' not in log
        assert server.payload == b'sample\0binary\n\0'
        if docker:
            assert 'NATIVE DOCKER CLIENT PASS' in log and 'Docker version 28.5.2' in log
        if plugins:
            assert 'NATIVE PLUGINS PASS' in log and 'v2.40.3' in log and 'v0.29.1' in log
        if pair:
            assert 'NEXUS_REMOTE_CONTAINER_OK' in log and 'NEXUS REMOTE PASS' in log


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--docker', action='store_true')
    parser.add_argument('--engine', action='store_true')
    parser.add_argument('--plugins', action='store_true')
    args = parser.parse_args()
    if args.plugins and not args.engine:
        parser.error('--plugins requires --engine')
    with tempfile.TemporaryDirectory(prefix='nexus-dav-') as directory:
        with nexus_engine.companion(build) if args.engine else contextlib.nullcontext() as pair:
            run(Path(directory), args.docker or args.engine, pair, args.plugins)
