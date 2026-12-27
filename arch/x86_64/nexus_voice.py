"""Build the guest voice client and stage a pinned, offline US English recognizer."""
import hashlib
import importlib.util
import io
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile
_debmirror_spec = importlib.util.spec_from_file_location('debmirror', Path(__file__).resolve().parent / 'debmirror.py')
debmirror = importlib.util.module_from_spec(_debmirror_spec); _debmirror_spec.loader.exec_module(debmirror)   # Debian's mirror, then its archive

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BASE = 'https://deb.debian.org/debian/pool/main/p/pocketsphinx/'
PINS = (
    ('libpocketsphinx5_5.1.1-1_amd64.deb', 269624,
     '58f78809db2bfe3e37b6b82ff3572919d41318faefe294dd7de9a5490c50db8b'),
    ('pocketsphinx-en-us_5.1.1-1_all.deb', 24291044,
     '56c227292f03c20c36fdc0dc08331b1194cab7ccbafefcf2f485df6fed1c90f6'),
)
DATA = 'usr/share/nexus-voice/'
MODEL = './usr/share/pocketsphinx/model/en-us/'
MODEL_FILES = ('cmudict-en-us.dict', 'en-us.lm.bin', 'en-us/README', 'en-us/feat.params',
               'en-us/mdef', 'en-us/means', 'en-us/noisedict', 'en-us/sendump',
               'en-us/transition_matrices', 'en-us/variances')


def publish(path, data):
    if path.is_file() and not path.is_symlink() and path.read_bytes() == data:
        return
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as tmp:
        tmp.write(data)
    try:
        os.replace(tmp.name, path)
    finally:
        Path(tmp.name).unlink(missing_ok=True)


def package(cache, name, size, sha):
    path = cache / name
    if path.exists():
        if path.is_symlink() or not path.is_file() or path.stat().st_size != size:
            raise ValueError(f'Invalid voice cache file {path}')
        raw = path.read_bytes()
    else:
        print('Fetching', name, flush=True)
        with debmirror.open(BASE + name) as response:
            raw = response.read(size + 1)
    if len(raw) != size or hashlib.sha256(raw).hexdigest() != sha:
        raise ValueError(f'SHA-256 check failed for {name}')
    if not path.exists():
        publish(path, raw)
    return tarfile.open(fileobj=io.BytesIO(raw[raw.index(b'data.tar.') + 60:]))


def build(output, source=HERE / 'nexus_voice.c'):
    zig = shutil.which('zig') or ROOT / 'tools/zig-x86_64-windows-0.15.2/zig.exe'
    subprocess.run([zig, 'cc', '-target', 'x86_64-linux-gnu.2.41', '-std=c11',
                    '-Wall', '-Wextra', '-Werror', '-O2', '-fPIE', '-pie', '-s',
                    source, '-o', output], check=True)


def files():
    cache = Path(os.environ.get('NEXUS_VOICE_CACHE', HERE / 'out' / 'voice-cache'))
    cache.mkdir(parents=True, exist_ok=True)
    result = {DATA + 'commands.jsgf': HERE / 'nexus_voice.jsgf'}
    for index, pin in enumerate(PINS):
        pkg = pin[0].split('_')[0]
        members = {f'./usr/share/doc/{pkg}/copyright': f'usr/share/doc/{pkg}/copyright'}
        if index:
            members.update({MODEL + name: DATA + name for name in MODEL_FILES})
        else:
            members['./usr/lib/x86_64-linux-gnu/libpocketsphinx.so.5.0.0'] = DATA + 'libpocketsphinx.so.5'
        with package(cache, *pin) as archive:
            for name, dest in members.items():
                path = cache / dest.replace('/', '_')
                publish(path, archive.extractfile(name).read())
                result[dest] = path
    with tempfile.TemporaryDirectory(dir=cache) as tmp:
        binary = Path(tmp) / 'nexus-voice'
        build(binary)
        publish(cache / 'nexus-voice', binary.read_bytes())
    result['usr/bin/nexus-voice'] = cache / 'nexus-voice'
    return result


if __name__ == '__main__':
    staged = files()
    print(f'Verified {len(staged)} voice files, {sum(p.stat().st_size for p in staged.values())} bytes.')
