"""Extract one member from a .deb's data.tar.* (ar archive) without dpkg.
usage: python -I tests/conformance/deb_extract.py DEB MEMBER(./bin/busybox) OUTFILE"""
import io, lzma, sys, tarfile
deb, member, out = sys.argv[1], sys.argv[2], sys.argv[3]
data = open(deb, 'rb').read()
assert data[:8] == b'!<arch>\n'
pos = 8
while pos < len(data):
    name = data[pos:pos + 16].decode().strip(); size = int(data[pos + 48:pos + 58].decode().strip()); body = data[pos + 60:pos + 60 + size]
    pos += 60 + size + (size & 1)
    if name.startswith('data.tar'):
        raw = lzma.decompress(body) if name.endswith('.xz') else body
        with tarfile.open(fileobj=io.BytesIO(raw)) as t:
            f = t.extractfile(member); open(out, 'wb').write(f.read())
        print('extracted', member, '->', out); break
else:
    raise SystemExit('no data.tar in ' + deb)
