"""The update server of the nexus-update tests (test_update_script.py on the host, test_x64_update.py in the VM): one
folder per case, SOURCE=http(s)://HOST:PORT/CASE. Most cases lie: `cases()` builds what somebody who controls the server and
the network, but not the signing key, can offer."""
import datetime
import http.server
import importlib.util
import ipaddress
import re
import socket
import ssl
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DAY1, DAY2, DAY3 = '2026-12-25T08:00:00Z', '2026-12-26T08:00:00Z', '2026-12-27T08:00:00Z'
INDEX = 'nexusos-stable.txt'


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path); module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module); return module


TOOL = load('update_server_bundle', ROOT / 'arch/x86_64/update_bundle.py')


class UpdateServer(http.server.ThreadingHTTPServer):
    """cases: {case: (files, rule)}; rule(handler, name, data, start, nth) answers itself and returns True, or returns
    False for the normal answer (a file, byte ranges included). `requests` holds (case, name, first byte, status)."""
    daemon_threads = True

    def __init__(self, cases, tls=None):
        self.cases, self.requests, self.lock = dict(cases), [], threading.Lock(); server = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'; timeout = 60
            def log_message(self, *a): pass
            def note(self, code): server.requests.append((*self.asked, code))
            def head(self, code, length=None, **headers):
                self.note(code); self.send_response(code)
                for key, value in headers.items(): self.send_header(key.replace('_', '-'), value)
                if length is not None: self.send_header('Content-Length', str(length))
                self.send_header('Connection', 'close'); self.end_headers(); self.close_connection = True
            def body(self, data):
                try: self.wfile.write(data)
                except OSError: pass
            def do_GET(self):
                case, _, name = self.path.lstrip('/').partition('/'); span = re.fullmatch(r'bytes=(\d+)-', self.headers.get('Range', ''))
                start = int(span.group(1)) if span else 0
                with server.lock: nth = sum(1 for c, n, *_ in server.requests if (c, n) == (case, name)); self.asked = (case, name, start)
                files, rule = server.cases.get(case, ({}, None)); data = files.get(name)
                if rule and rule(self, name, data, start, nth): return
                if data is None: return self.head(404, 0)
                self.file(data, start)
            def file(self, data, start, limit=None):
                """The file from `start` on; limit: the connection ends after so many bytes of what was announced."""
                if start and start >= len(data): return self.head(416, 0, Content_Range='bytes */%d' % len(data))
                rest = data[start:]
                if start: self.head(206, len(rest), Content_Range='bytes %d-%d/%d' % (start, len(data) - 1, len(data)))
                else: self.head(200, len(rest))
                self.body(rest if limit is None else rest[:limit])
        super().__init__(('127.0.0.1', 0), Handler); self.port = self.server_address[1]
        if tls: self.socket = tls.wrap_socket(self.socket, server_side=True, do_handshake_on_connect=False)
        threading.Thread(target=self.serve_forever, daemon=True).start()

    def handle_error(self, request, client_address): pass   # broken connections are what this server is for

    def asked(self, case, name=None):
        return [r for r in self.requests if r[0] == case and (name is None or r[1] == name)]

    def close(self): self.shutdown(); self.server_close()


# ---- rules
def cut(size, ranges=True):
    """Every connection breaks after `size` bytes of the bundle."""
    def rule(h, name, data, start, nth):
        if not name.endswith('.nxu'): return False
        h.file(data, start if ranges else 0, size if ranges or nth == 0 else None); return True
    return rule


def breaks_then_fails(size):
    """The bundle's first connection breaks after `size` bytes, then the server only has errors."""
    def rule(h, name, data, start, nth):
        if not name.endswith('.nxu'): return False
        if nth: h.head(503, 0)
        else: h.file(data, start, size)
        return True
    return rule


def redirect(target, names=('',)):
    def rule(h, name, data, start, nth):
        if not name.endswith(tuple(names)): return False
        h.head(302, 0, Location=target(h, name) if callable(target) else target); return True
    return rule


def endless(h, name, data, start, nth):   # an index without an end
    h.head(200)
    for _ in range(400):
        try: h.wfile.write(b'NexusOS-Channel: 1\n' * 1000)
        except OSError: break
    return True


def headers_without_end(h, name, data, start, nth):
    h.note(200)
    try:
        h.wfile.write(b'HTTP/1.1 200 OK\r\n')
        for i in range(20000): h.wfile.write(b'X-Fill-%d: %s\r\n' % (i, b'x' * 1000))
    except OSError: pass
    h.close_connection = True; return True


def old_signature_once(wrong):
    """A release is being replaced: the first request for the signature still gets the previous one."""
    def rule(h, name, data, start, nth):
        if not name.endswith('.sig') or nth: return False
        h.file(wrong, start); return True
    return rule


def lost_once(h, name, data, start, nth):   # the first request for a file gets no answer
    if nth: return False
    h.note(0); h.close_connection = True; return True


def cases(key, other, running, new, bundle, foreign, manifest):
    """{case: (files, rule)}. key signs releases, other is a stranger's key; running: this system's version, new: the
    offered one, bundle: its file, foreign: the same signed by the stranger; manifest: (MANIFEST, MANIFEST.sig) of a bundle."""
    name = 'nexusos-%s.nxu' % new

    def release(version=new, date=DAY2, data=bundle, stated=None, signer=key, channel='stable', bundle_name=name):
        text = TOOL.index_text(channel, version, date, bundle_name, bundle if stated is None else stated, ['Test release %s.' % version, 'Second line; $(touch owned) `id` \\n.'])
        return {INDEX: text, INDEX + '.sig': signer.detach_sign(text), bundle_name: data}
    good = release(); flipped = bundle[:len(bundle) // 2] + bytes([bundle[len(bundle) // 2] ^ 1]) + bundle[len(bundle) // 2 + 1:]
    stranger = release(signer=other); replayed = release(date=DAY1)
    return {
        'good': (good, None),
        # the index
        'badsig': (stranger, None),                                                          # signed by somebody else
        'edited': ({**good, INDEX: good[INDEX].replace(b'Test', b'Best')}, None),            # changed after signing
        'nosig': ({INDEX: good[INDEX], name: bundle}, None),
        'manifest': ({**good, INDEX: manifest[0], INDEX + '.sig': manifest[1]}, None),       # signed, but not an index
        'channel': (release(channel='beta'), None),                                          # another channel's index
        'path': (release(bundle_name='../../etc/x.nxu'), None),
        'endless': (good, endless), 'headers': (good, headers_without_end),
        'swap': (good, old_signature_once(stranger[INDEX + '.sig'])), 'lost': (good, lost_once),
        # its age and version
        'replay': (replayed, None), 'same': (release(version=running), None), 'older': (release(version='2026.1.1', date=DAY3), None),
        # the bundle
        'changed': ({**good, name: flipped}, None), 'short': ({**good, name: bundle[:-5000]}, None), 'long': ({**good, name: bundle + bytes(5000)}, None),
        'mixed': (release(version=new + '.9'), None),                                        # an index that names another version's bundle
        'foreign': (release(data=foreign, stated=foreign), None),                            # the index is right, the bundle signed by somebody else
        'damaged': (release(data=flipped, stated=flipped), None),                            # ... or does not match its own manifest
        'missing': ({k: v for k, v in good.items() if k != name}, None),
        # the way there
        'file': (good, redirect('file:///etc/passwd')), 'ftp': (good, redirect('ftp://127.0.0.1/x')),
        'circle': (good, redirect(lambda h, n: '/circle/' + n)), 'option': (good, redirect('--post-file=/etc/shadow')),
        'userinfo': (good, redirect('https://github.com@127.0.0.1/x')),
        'moved': (good, lambda h, n, d, s, nth: redirect('/good/' + n)(h, n, d, s, nth)),    # an ordinary redirect
        'cut': (good, cut(len(bundle) // 3)), 'norange': (good, cut(len(bundle) // 3, ranges=False)),
        'breaks': (good, breaks_then_fails(len(bundle) // 2)),
        'error': (good, lambda h, n, d, s, nth: h.head(503, 0) or True),
    }


def test_authority(folder, names=('updates.test',), addresses=('127.0.0.1', '10.0.2.2')):
    """A throwaway certificate authority and a server certificate: (the CA as PEM text, the server's SSLContext)."""
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
    from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID
    now = datetime.datetime.now(datetime.timezone.utc); folder = Path(folder); folder.mkdir(parents=True, exist_ok=True)

    def make(cn, issuer=None, issuer_key=None, extra=()):
        ski = lambda k: x509.SubjectKeyIdentifier.from_public_key(k.public_key())
        key = rsa.generate_private_key(public_exponent=65537, key_size=2048); subject = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, cn)])
        b = x509.CertificateBuilder().subject_name(subject).issuer_name(issuer or subject).public_key(key.public_key()).serial_number(x509.random_serial_number())
        b = b.not_valid_before(now - datetime.timedelta(days=2)).not_valid_after(now + datetime.timedelta(days=30)).add_extension(x509.BasicConstraints(ca=issuer is None, path_length=None), critical=True)
        b = b.add_extension(ski(key), False).add_extension(x509.AuthorityKeyIdentifier.from_issuer_subject_key_identifier(ski(issuer_key or key)), False)
        if issuer is None: b = b.add_extension(x509.KeyUsage(False, False, False, False, False, True, True, False, False), True)
        for ext, critical in extra: b = b.add_extension(ext, critical)
        return key, b.sign(issuer_key or key, hashes.SHA256())
    ca_key, ca = make('NexusOS update test authority')
    san = x509.SubjectAlternativeName([x509.DNSName(n) for n in names] + [x509.IPAddress(ipaddress.ip_address(a)) for a in addresses])
    key, cert = make(names[0], ca.subject, ca_key, [(san, False), (x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH]), False)])
    pem = lambda c: c.public_bytes(serialization.Encoding.PEM)
    chain, private = folder / 'server.pem', folder / 'server.key'
    chain.write_bytes(pem(cert) + pem(ca)); private.write_bytes(key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.TraditionalOpenSSL, serialization.NoEncryption()))
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); context.load_cert_chain(str(chain), str(private))
    return pem(ca).decode(), context


def free_port():   # a port nobody listens on
    with socket.socket() as s: s.bind(('127.0.0.1', 0)); return s.getsockname()[1]


def wait_for(condition, seconds):
    end = time.time() + seconds
    while time.time() < end:
        if condition(): return True
        time.sleep(0.1)
    return False
