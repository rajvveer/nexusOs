"""Portable Nexus Fork projects, with no guest, network, or installed disk."""
import hashlib
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import nexus_fork_package as package


def fixture(records, header=b'aurora-lab-v1\nLesson\n12:40\n'):
    """Make a correctly checksummed untrusted package without passing through pack()."""
    body = header + records
    return b'NXFORK/1\n' + hashlib.sha256(body).hexdigest().encode() + b'\n' + body


class ForkPackageTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='fork-package-')
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.share = self.folder / 'Lesson.nxfork'
        self.files = {'hello.sh': b'#!/bin/sh\necho Hi\n', 'README.md': 'नमस्ते\r\n'.encode()}
        self.blob = package.pack('Hello, NexusOS', '12:40', self.files)

    def test_file_and_link_round_trip_exact_bytes(self):
        package.write(self.share, self.blob)
        link = package.link(self.blob)
        self.assertRegex(link, r'^nexusfork:[a-zA-Z0-9_-]+$')
        for source in (self.share, str(self.share), link):
            data = package.read(source)
            self.assertEqual(data, self.blob)
            self.assertEqual(package.unpack(data), ('Hello, NexusOS', '12:40', self.files))
        self.assertEqual(package.pack('Hello, NexusOS', '12:40', dict(reversed(self.files.items()))), self.blob)
        self.assertEqual(package.unpack(fixture(b'empty.c 0\n\n')), ('Lesson', '12:40', {'empty.c': b''}))

    def test_write_does_not_clobber_or_publish_invalid_input(self):
        with self.assertRaises(ValueError):
            package.write(self.share, self.blob[:-1])
        self.assertFalse(self.share.exists())
        self.share.write_bytes(b'keep')
        with self.assertRaises(FileExistsError):
            package.write(self.share, self.blob)
        self.assertEqual(self.share.read_bytes(), b'keep')
        with self.assertRaises(ValueError):
            package.write(self.folder / 'wrong.cmd', self.blob)

    def test_only_selected_flat_files_no_host_metadata(self):
        (self.folder / 'private.txt').write_bytes(b'never selected')
        paths = []
        for name, data in self.files.items():
            path = self.folder / name
            path.write_bytes(data)
            paths.append(path)
        self.assertEqual(package.collect(paths), self.files)
        self.assertEqual(package.pack('Hello, NexusOS', '12:40', package.collect(paths)), self.blob)
        with self.assertRaises(ValueError):
            package.collect(paths + [paths[0]])
        with self.assertRaises(ValueError):
            package.collect([])
        ssh = self.folder / '.ssh'
        ssh.mkdir()
        candidate = ssh / 'notes.txt'
        candidate.write_bytes(b'private')
        with self.assertRaises(ValueError):
            package.collect([candidate])

    def test_reject_links_directories_and_oversized_inputs(self):
        file = self.folder / 'source.py'
        file.write_bytes(b'large' * 60000)
        with self.assertRaises(ValueError):
            package.collect([file])
        file.write_bytes(b'print(1)')
        other = self.folder / 'alias.py'
        other.hardlink_to(file)
        with self.assertRaises(ValueError):
            package.collect([other])
        directory = self.folder / 'example.py'
        directory.mkdir()
        with self.assertRaises(ValueError):
            package.collect([directory])
        self.share.write_bytes(bytes((1 << 20) + 2049))
        with self.assertRaises(ValueError):
            package.read(self.share)

    def test_refuse_device_remote_and_alternate_stream_paths(self):
        for text in (r'\\host\path\lab.nxfork', '//host/path/lab.nxfork', 'https://host/lab.nxfork',
                     r'\\?\D:\lab.nxfork', r'\\.\lab.nxfork', 'file.nxfork:stream.nxfork',
                     'NUL.nxfork', 'con.example.nxfork', 'file:///tmp/file.nxfork'):
            with self.subTest(text=text), self.assertRaises(ValueError):
                package.read(text)

    def test_checksum_damage_caught_before_import_and_sharing(self):
        for damaged in (self.blob.replace(b'12:40', b'13:40'), self.blob.replace(b'Hi', b'No'),
                        self.blob[:-1], self.blob + b'\0', b'', b'nonsense'):
            self.share.write_bytes(damaged)
            with self.assertRaises(ValueError):
                package.read(self.share)
            with self.assertRaises(ValueError):
                package.link(damaged)

    def test_untrusted_packages_with_recomputed_digest(self):
        for header in (b'other-vm\nTitle\n\n', b'aurora-lab-v1\n \n\n', b'aurora-lab-v1\nTitle\r\n\n',
                       b'aurora-lab-v1\nTitle\n\xff\n', b'aurora-lab-v1\nTitle\n' + b'a' * 49 + b'\n'):
            with self.subTest(header=header), self.assertRaises(ValueError):
                package.unpack(fixture(b't.txt 1\nx\n', header))
        for record in (b'', b'A.c 0\n\na.C 0\n\n', b'../x.py 0\n\n', b'evil.exe 1\nx\n', b's.py 1\n\xff\n',
                       b'x.py -1\nx\n', b'x.py 2\nx\n', b'x.py 0\n\njunk', b't.txt 00\n\n',
                       b't.txt ' + b'9' * 10000 + b'\n', b't.txt 13\npassword=oops\n'):
            with self.subTest(record=record[:60]), self.assertRaises(ValueError):
                package.unpack(fixture(record))

    def test_flat_non_sensitive_names_and_text_only(self):
        for name in ('../notes.txt', 'D:/test.py', 'a\\b.py', '.env.txt', 'run.bat', 'CON.txt', 'aux.foo.py',
                     'data.txt:more.py', 'hello~1.c', 'a' * 45 + '.txt', 'private key.pem', 'credentials.json',
                     'my-secret.yaml', 'cookies.txt', 'id_rsa.txt', 'oauth_token.txt', 'a.txt\n', 'a..b.txt',
                     'n0000001.c', 'N0000002.TXT'):
            with self.subTest(name=name), self.assertRaises(ValueError):
                package.pack('Lab', '', {name: b'ok'})
        for data in (b'\xff', b'\x7fELF', b'a\0b', b'\x1b[5m', b'-----BEGIN OPENSSH PRIVATE KEY-----',
                     b'API_KEY = "example"', b'{"access_token":"value"}', b'https://user:pass@example.com',
                     b'Authorization: Bearer example', b'ghp_' + b'X' * 36, 'fake\u202ename'.encode()):
            with self.subTest(data=data), self.assertRaises(ValueError):
                package.pack('Lab', '', {'notes.txt': data})
        for title in ('', '  ', 'two\nlines', 'secret=example', 'bad\x00', 'ह' * 27, 'bad\u202e', '\ud800'):
            with self.subTest(title=title), self.assertRaises(ValueError):
                package.pack(title, '', self.files)
        with self.assertRaises(ValueError):
            package.pack('Lab', '', {'a.py': b'ok', 'A.PY': b'ok'})

    def test_limits_apply_in_both_directions(self):
        full = {str(k) + '.txt': b'a' * (256 << 10) for k in range(4)}
        blob = package.pack('T' * 80, 'C' * 48, full)
        self.assertEqual(package.unpack(blob)[2], full)
        with self.assertRaises(ValueError):
            package.link(blob)
        for files in ({}, {'hello.txt': b'x' * ((256 << 10) + 1)}, {**full, 'overflow.txt': b'a'},
                      {str(k) + '.txt': b'' for k in range(25)}):
            with self.assertRaises(ValueError):
                package.pack('Lab', '', files)
        with self.assertRaises(ValueError):
            package.unpack(fixture(b''.join(f'{k}.txt 0\n\n'.encode() for k in range(25))))
        with self.assertRaises(ValueError):
            package.unpack(fixture(b'a.py 262145\n' + b'x' * 262145 + b'\n'))

    def test_inline_link_is_strictly_bounded_and_unambiguous(self):
        link = package.link(self.blob)
        for source in ('nexusfork:', 'nexusfork:A', link + '=', link + '\n', link + '!', link[:-4],
                       'nexusfork:' + 'a' * 8192, link.replace('nexusfork:', 'nexusfork://')):
            with self.assertRaises(ValueError):
                package.read(source)


if __name__ == '__main__':
    unittest.main()
