"""Exercise the native Linux root filesystem importer with local Docker-style fixtures."""
import hashlib
import io
import json
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import nexus_rootfs as root


def archive(items):
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode='w') as tar:
        for name, data in items:
            info = tarfile.TarInfo(name)
            if data is None:
                info.type = tarfile.SYMTYPE
                info.linkname = '../outside'
                data = b''
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
    return out.getvalue()


class TestImport(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.path = Path(temp.name) / 'export.tar'

    def test_files_and_fail_closed(self):
        self.path.write_bytes(archive([('./bin/app', b'fixture')]))
        self.assertEqual(root.files(self.path, None)[root.PREFIX + '/bin/app'], b'fixture')
        for names in [('../escape',), ('/etc/password',), ('bin\\x',), ('C:x',),
                      ('app', 'app'), ('App/x', 'app/z'), ('link',), ('a', 'a/b')]:
            self.path.write_bytes(archive([(n, None if n == 'link' else b'x') for n in names]))
            with self.assertRaises(ValueError, msg=names):
                root.files(self.path, None)

    def test_layer_order_and_integrity(self):
        lower = archive([('foo', b'old'), ('hidden', b'old'), ('folder/gone', b'gone')])
        upper = archive([('foo', b'new'), ('folder/visible', b'yes'),
                         ('.wh.hidden', b''), ('folder/.wh..wh..opq', b'')])
        digests = ['sha256:' + hashlib.sha256(blob).hexdigest() for blob in (lower, upper)]
        config = {'os': 'linux', 'architecture': 'amd64', 'rootfs': {'diff_ids': digests}}
        entries = [('manifest.json', b'[{"Config":"config","Layers":["1","2"]}]'),
                   ('config', json.dumps(config).encode()), ('1', lower), ('2', upper)]
        self.path.write_bytes(archive(entries))
        self.assertEqual(root.flatten(self.path), {'foo': b'new', 'folder/visible': b'yes'})
        entries[-1] = ('2', lower)
        self.path.write_bytes(archive(entries))
        with self.assertRaises(ValueError):
            root.flatten(self.path)


if __name__ == '__main__':
    unittest.main()
