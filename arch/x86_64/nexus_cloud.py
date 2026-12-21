"""Stage a verified x86-64 Linux rclone and its documentation into the guest."""
import hashlib
import io
import os
from pathlib import Path
import tempfile
import urllib.request
import zipfile

VERSION = 'v1.76.1'
NAME = f'rclone-{VERSION}-linux-amd64'
URL = f'https://github.com/rclone/rclone/releases/download/{VERSION}/{NAME}.zip'
SHA256 = '76e009a1d5d9325eeec3f9e0f6140c48f7b06a8cc66cec4d8ce8f1024ffa6c31'


def _publish(path, data):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as tmp:
        tmp.write(data)
    try:
        os.replace(tmp.name, path)
    finally:
        Path(tmp.name).unlink(missing_ok=True)


def files():
    cache = Path(os.environ.get('NEXUS_CLOUD_CACHE', Path(__file__).parent / 'out' / 'cloud-cache'))
    cache.mkdir(parents=True, exist_ok=True)
    archive = cache / (NAME + '.zip')
    cached = archive.is_file()
    if cached:
        data = archive.read_bytes()
    else:
        print('Fetching', URL, flush=True)
        with urllib.request.urlopen(URL, timeout=150) as response:
            data = response.read(64 << 20)
    if hashlib.sha256(data).hexdigest() != SHA256:
        raise ValueError('rclone archive failed SHA-256 verification: ' + str(archive))
    if not cached:
        _publish(archive, data)

    result = {}
    with zipfile.ZipFile(io.BytesIO(data)) as package:
        for dest in ('usr/bin/rclone', 'usr/share/doc/rclone/README.txt'):
            member = Path(dest).name
            content = package.read(NAME + '/' + member)
            path = cache / (NAME + '-' + member)
            if not path.is_file() or path.read_bytes() != content:
                _publish(path, content)
            result[dest] = path
    return result
