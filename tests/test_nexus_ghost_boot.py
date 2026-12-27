"""Exercise Ghost on a new isolated NexusOS demo. No Windows input devices."""
import argparse
from pathlib import Path
import shutil
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import qmp_local
from PIL import Image

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('work', type=Path)
parser.add_argument('--runtime', type=Path)
parser.add_argument('--kit', type=Path, help='test the extracted Windows kit')
parser.add_argument('--tcg', action='store_true')
parser.add_argument('--local', action='store_true', help='run installed local model instead of API fixture')
parser.add_argument('--vision', action='store_true', help='also exercise installed local vision model')
args = parser.parse_args()
root = (args.kit or Path(__file__).resolve().parents[1]).resolve()
sys.path.insert(0, str(root / 'arch/x86_64'))
import nexus_fork as fork
import json
import threading
import nexus_ghost_preview
import nexus_ghost_consent
from nexus_ghost_api import ApiModel

work = args.work.resolve()
work.mkdir(exist_ok=True, parents=True)
store = fork.Store(work / 'library', args.runtime)


import nexus_ghost as ghost
from unittest.mock import patch

# No credentials, API requests, host captures, input devices or visible dialogs.
steps = [{'action': 'click', 'x': 734, 'y': 297, 'reason': 'Open selected file in Notes'},
         {'action': 'key', 'value': 'ctrl+a', 'reason': 'Select test buffer'},
         {'action': 'type', 'value': 'Ghost 42', 'reason': 'Write a test phrase'}]
seen, requests, spoken, responses, approvals = [], [], [], [], []
stopped = threading.Event()
raw_frame = ghost.frame


def trace_frame(ident, kind, text):
    if kind != 'P' or not responses or responses[-1][0] != 'P':
        print('Response', kind, '%.3fs' % (time.monotonic() - began[0]), len(text.encode()), 'bytes')
    responses.append((kind, text))
    return raw_frame(ident, kind, text)


# Use a private streaming HTTPS server with an ephemeral test certificate.
# Nothing is installed in the Windows trust store.
from contextlib import contextmanager


@contextmanager
def provider_fixture():
    if args.local:
        yield
        return
    import datetime
    import http.client
    import http.server
    import ipaddress
    import ssl
    import tempfile
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *unused):
            pass

        def do_POST(self):
            assert self.path == '/v1/chat/completions'
            assert self.headers.get('Authorization') == 'Bearer dummy-test'
            data = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            assert data['stream'] and data['model'] == 'offline-fixture'
            prompt = data['messages'][-1]['content']
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.end_headers()

            def delta(text):
                msg = json.dumps(dict(choices=[dict(delta=dict(content=text))]))
                self.wfile.write(('data: ' + msg + '\n\n').encode())
                self.wfile.flush()

            if isinstance(prompt, list):
                assert prompt[1]['image_url']['url'].startswith('data:image/png;base64,')
                if 'Propose ONE step' in prompt[0]['text']:
                    delta(json.dumps(steps[len(seen)]))
                else:
                    delta('A NexusOS desktop with Ghost.')
            elif prompt == 'stop me':
                self.connection.settimeout(4)
                try:
                    if self.rfile.read(1) == b'':
                        stopped.set()
                except (ConnectionResetError, ssl.SSLError):
                    stopped.set()
                return
            else:
                delta('This file prints' if 'Selected file' in prompt else 'The answer is')
                time.sleep(.5)
                delta(' Hello, Nexus! on three lines.' if 'Selected file' in prompt else ' four.\n[[open:calculator]]')
            self.wfile.write(b'data: [DONE]\n\n')

    server_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    key = ec.generate_private_key(ec.SECP256R1())
    subject = x509.Name([x509.NameAttribute(x509.NameOID.COMMON_NAME, 'Ghost test')])
    now = datetime.datetime.now(datetime.timezone.utc)
    ip = '127.0.0.1'
    certificate = (x509.CertificateBuilder().subject_name(subject).issuer_name(subject)
                   .public_key(key.public_key()).serial_number(x509.random_serial_number())
                   .not_valid_before(now - datetime.timedelta(minutes=1))
                   .not_valid_after(now + datetime.timedelta(minutes=30))
                   .add_extension(x509.SubjectAlternativeName([x509.IPAddress(ipaddress.ip_address(ip))]), False)
                   .sign(key, hashes.SHA256()))
    pem = serialization.Encoding.PEM
    cert = certificate.public_bytes(pem)
    client_ctx = ssl.create_default_context(cadata=cert.decode('ascii'))
    with tempfile.TemporaryDirectory(dir=work) as temp:
        path = Path(temp) / 'test.pem'
        path.write_bytes(cert + key.private_bytes(pem, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
        server_ctx.load_cert_chain(path)
    connect = http.client.HTTPSConnection
    with http.server.ThreadingHTTPServer((ip, 0), Handler) as server:
        server.socket = server_ctx.wrap_socket(server.socket, server_side=True)
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()

        def connect_fixture(host, timeout):
            assert host == 'api.openai.com'
            return connect(ip, server.server_port, timeout=timeout, context=client_ctx)
        try:
            from types import SimpleNamespace
            import nexus_ghost_api
            transport = SimpleNamespace(HTTPSConnection=connect_fixture, HTTPException=http.client.HTTPException)
            with patch.object(nexus_ghost_api, 'http', SimpleNamespace(client=transport)):
                yield
        finally:
            server.shutdown()
            worker.join()


def review(image, step, cancel):
    if args.local:
        assert step['action'] == 'point' and 704 < step['x'] < 800 and 90 < step['y'] < 130
        seen.append(step)
        return 'apply'
    assert step == steps[len(seen)]
    assert ghost.guide.dimensions(image) == (1920, 1080)
    seen.append(step)
    (work / ('step-%s.png' % len(seen))).write_bytes(image)
    return 'next' if len(seen) < len(steps) else 'apply'


def approve(kind, cancel, **kw):
    approvals.append(kind)
    return 'open notes' if kind == 'voice' else 'yes'


began = [0]


class TestBridge(ghost.Bridge):
    def __init__(self, folder, **options):
        super().__init__(folder, **options)
        self.confirm = approve

    def _respond(self, *args):
        began[0] = time.monotonic()
        requests.append(args[1:4])
        print('Request', args[1], len(args[2]), len(args[3]))
        super()._respond(*args)


def boot(name):
    monitor = qmp_local.QmpMonitor(work, timeout=15)
    with store.session(name, monitor=monitor.argument, tcg=args.tcg) as (proc, log):
        def wait(marker, seconds=45, count=1):
            end = time.monotonic() + seconds
            while time.monotonic() < end:
                text = log.read_text(errors='replace') if log.exists() else ''
                if 'KERNEL_FAULT' in text or 'USER_FAULT' in text:
                    raise AssertionError('Fault in guest')
                if text.count(marker) >= count:
                    print('PASS', name, marker, flush=True)
                    return
                if proc.poll() is not None:
                    break
                time.sleep(.15)
            raise AssertionError('Missing ' + marker + '\n' + text[-2000:])

        try:
            with monitor.open() as qmp:
                def key(code):
                    qmp.command('human-monitor-command', {'command-line': 'sendkey ' + code + ' 50'})
                    time.sleep(.17)

                def type_text(line):
                    for c in line:
                        key({' ': 'spc', '.': 'dot', '>': 'shift-dot'}.get(c, c))
                def enter(line):
                    type_text(line)
                    key('ret')

                def shot(label):
                    path = work / (name + '-' + label + '.ppm')
                    time.sleep(.65)
                    qmp.command('screendump', {'filename': str(path)})
                    with Image.open(path) as im:
                        im.save(path.with_suffix('.png'))
                    path.unlink()

                wait('AURORA READY', 115)
                wait('FORK READY')
                wait('AURORA APP OPEN app=fork')
                time.sleep(.9)
                shot('welcome')
                key('ctrl-shift-spc')
                wait('GHOST READY',15)
                time.sleep(.7)
                shot('ghost')
                enter('what is two plus two')
                wait('GHOST RESPONSE', 195)
                shot('answer')
                assert requests[0] == ('Q', 'what is two plus two', '')
                assert responses[-1][0] == ('T' if args.local else 'D'), responses[-1]
                if not args.local:
                    assert approvals == ['api'] and any(r[0] == 'P' for r in responses)
                    assert 'AURORA APP OPEN app=calculator' not in log.read_text(errors='replace')
                    for _ in range(4):
                        key('tab')
                    key('ret')
                    wait('AURORA APP OPEN app=calculator', 10)
                    # Opening the process precedes mapping and focus. On a busy
                    # machine Alt+F4 could still close Ghost during that gap.
                    wait('AURORA WINDOW app=nexus.calculator ', 15)
                    key('alt-f4')
                    wait('AURORA APP CLOSED app=calculator')
                    time.sleep(.45)
                key('ctrl-n')
                start = time.monotonic()
                enter('notes kholo')
                wait('GHOST RESPONSE', 5, 2)
                assert len(requests) == 1
                print('Local proposal after Enter %.3fs (includes 170ms input delay)' % (time.monotonic()-start-11*.17))
                shot('confirm')
                for _ in range(4):
                    key('tab')
                key('ret')
                wait('AURORA APP OPEN app=notes', 10)
                wait('AURORA WINDOW app=nexus.notes ', 15)
                key('alt-f4')
                wait('AURORA APP CLOSED app=notes')
                time.sleep(.5)
                key('alt-f4')
                wait('AURORA APP CLOSED app=ghost')
                time.sleep(.5)
                key('down')
                key('shift-tab')
                key('ret')
                wait('GHOST READY', 12, 2)
                time.sleep(.7)
                key('ctrl-i')
                shot('include')
                enter('explain this code')
                wait('GHOST RESPONSE', 195, 3)
                shot('lesson')
                assert requests[-1] == ('Q', 'explain this code', fork.DEMO['hello.py'].decode()), requests[-1][:2]
                assert responses[-1][0] == 'T', responses[-1]
                key('ctrl-r')
                wait('GHOST RESPONSE', 10, 4)
                assert spoken and spoken[-1] == responses[-2][1]
                if args.vision or not args.local:
                    time.sleep(2)
                    type_text('what app is visible')
                    key('ctrl-k')
                    wait('GHOST RESPONSE', 210, 5)
                    shot('vision')
                    assert requests[-1][0] == 'S' and 'screen' in approvals
                    assert responses[-1][0] == 'T', responses[-1]
                if args.local and args.vision:
                    type_text('terminal kaha hai')
                    key('ctrl-g')
                    wait('GHOST RESPONSE', 30, 6)
                    assert len(seen) == 1 and responses[-1][0] == 'T', responses[-1]
                    print('PASS offline screen text and Terminal coordinates', seen[0]['x'], seen[0]['y'])
                if not args.local:
                    time.sleep(2)
                    key('ctrl-m')
                    wait('GHOST RESPONSE', 10, 6)
                    assert 'voice' in approvals and responses[-1][0] == 'U'
                    enter('stop me')
                    time.sleep(.45)
                    key('esc')
                    wait('GHOST RESPONSE', 10, 7)
                    assert stopped.wait(3)
                    type_text('edit selected file')
                    key('ctrl-g')
                    wait('GHOST RESPONSE', 25, 8)
                    shot('guided')
                    assert len(seen) == 3 and responses[-1][0] == 'T', (len(seen), responses[-1])
                    wait('AURORA APP OPEN app=notes', 6, 2)
                    key('ctrl-s')
                    wait('AURORA NOTES SAVED bytes=8 path=/home/nexus/Project/hello.py', 8)
                qmp.command('system_powerdown')
                wait('AURORA POWER dialog open')
                time.sleep(.7)
                qmp.command('system_powerdown')
                assert proc.wait(timeout=90) == 33
                wait('DESKTOP EXIT status=0')
        finally:
            for src in (log, log.parent / 'qemu.log'):
                if src.exists():
                    shutil.copyfile(src, work / (name + '-' + src.name))


store.demo('Demo')
assert store.list()[0]['ghost']
if not args.local:
    store.ghost_model = ApiModel('OpenAI', 'offline-fixture', 'dummy-test')
with (provider_fixture(), patch.object(ghost, 'Bridge', TestBridge), patch.object(ghost, 'frame', trace_frame),
      patch.object(nexus_ghost_preview, 'review', review),
      patch.object(nexus_ghost_consent, 'speak', lambda text, cancel: spoken.append(text))):
    boot('Demo')
if not args.local:
    output = fork.package.unpack(store.preview('Demo', ['hello.py'], '12:40'))[2]
    assert output['hello.py'] == b'Ghost 42'
    print('PASS reviewed click, select and type in isolated project')
print('PASS Ghost session')
