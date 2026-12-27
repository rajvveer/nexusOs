"""Exercise the standalone lesson renderer with inert, synthetic projects."""
import base64
import hashlib
from html.parser import HTMLParser
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import nexus_fork_card as card
import nexus_fork_package as package


class Lesson(HTMLParser):
    def __init__(self, page):
        super().__init__()
        self.ids, self.tags, self.policy = {}, [], ''
        self.parts = {name: [] for name in ('script', 'style', 'code', 'textarea', 'title', 'bdi')}
        self.current = None
        self.feed(page)
        self.close()

    def handle_starttag(self, tag, attrs):
        attrs = dict(attrs)
        self.tags.append((tag, attrs))
        if 'id' in attrs:
            if attrs['id'] in self.ids:
                raise ValueError('Repeated id')
            self.ids[attrs['id']] = attrs
        if tag == 'meta' and attrs.get('http-equiv') == 'Content-Security-Policy':
            self.policy = attrs['content']
        if tag in self.parts:
            self.parts[tag].append('')
            self.current = tag

    def handle_endtag(self, tag):
        if tag == self.current:
            self.current = None

    def handle_data(self, data):
        if self.current:
            self.parts[self.current][-1] += data

    def package_bytes(self):
        return base64.b64decode(self.ids['download']['href'].split(',', 1)[1], validate=True)


class LessonTest(unittest.TestCase):
    def test_data_link_and_download(self):
        files = {'hello.sh': b'echo hi', 'README.md': b'\n# Remix it\n'}
        blob = package.pack('First lesson', '12:40', files)
        doc = Lesson(card.render(blob))
        self.assertEqual(doc.package_bytes(), blob)
        self.assertTrue(doc.ids['download']['download'].endswith('.nxfork'))
        self.assertIn('copy-link', doc.ids)
        self.assertIn('12:40', doc.parts['bdi'])
        self.assertEqual(package.read(doc.parts['textarea'][0]), blob)
        self.assertEqual(doc.parts['code'][:-1], ['\n# Remix it\n', 'echo hi'])
        self.assertEqual(doc.parts['code'][-1], hashlib.sha256(blob).hexdigest())
        for i in range(len(files)):
            self.assertIn(f'file-{i}', doc.ids)
            self.assertEqual(doc.ids[f'tab-{i}']['href'], f'#file-{i}')

    def test_project_markup_is_inert(self):
        title = 'A</title><script>bad()</script> & "B"'
        chapter = '</bdi><img src=x onerror=bad()>'
        text = '\n</code></pre><iframe srcdoc="x"></iframe>\r\n<style>p{}</style>\r&#x3c;'
        blob = package.pack(title, chapter, {'demo.html': text.encode()})
        doc = Lesson(card.render(blob))
        self.assertEqual(doc.parts['code'][0], text)
        self.assertIn(title, doc.parts['bdi'])
        self.assertIn(chapter, doc.parts['bdi'])
        self.assertEqual(doc.parts['script'], [card._SCRIPT])
        self.assertEqual(doc.parts['style'], [card._STYLE])
        for tag, attrs in doc.tags:
            self.assertNotIn(tag, ('img', 'iframe', 'object', 'embed', 'form', 'base', 'link'))
            self.assertNotIn('src', attrs)
            self.assertFalse(any(k.startswith('on') for k in attrs))
            if 'href' in attrs:
                self.assertTrue(attrs['href'].startswith(('#file-', 'data:application/octet-stream;base64,')))
        self.assertNotIn('innerHTML', doc.parts['script'][0])

    def test_policy_permits_only_bundled_style_and_script(self):
        blob = package.pack('Unicode \u2600', '', {'one.txt': b''})
        doc = Lesson(card.render(blob))
        self.assertIn("default-src 'none'", doc.policy)
        self.assertNotIn('unsafe-', doc.policy)
        for tag in ('script', 'style'):
            content, = doc.parts[tag]
            digest = base64.b64encode(hashlib.sha256(content.encode()).digest()).decode()
            self.assertIn(f"{tag}-src 'sha256-{digest}'", doc.policy)
        self.assertEqual(doc.parts['code'][0], '')

    def test_large_file_is_complete_without_link(self):
        data = b'\xef\xbb\xbf' + b'a' * (package.MAX_FILE - 3)
        blob = package.pack('Book', '', {'one.txt': data})
        doc = Lesson(card.render(blob))
        self.assertEqual(doc.package_bytes(), blob)
        self.assertEqual(doc.parts['code'][0].encode(), data)
        self.assertNotIn('copy-link', doc.ids)
        self.assertNotIn('link-value', doc.ids)
        self.assertFalse(doc.parts['textarea'])

    def test_corruption_rejected_before_rendering(self):
        blob = package.pack('Intro', '', {'code.js': b'void 0'})
        for invalid in (b'', blob[:-2] + b'1\n', blob + b'junk'):
            with self.assertRaises(ValueError):
                card.render(invalid)


class CourseTest(unittest.TestCase):
    @staticmethod
    def lesson(chapter, title='Getting started', text=b'print(1)'):
        return package.pack(title, chapter, {'main.py': text})

    def test_timeline_and_scoped_downloads_without_javascript(self):
        blobs = [self.lesson('12:40', text=b'print(3)'), self.lesson('Intro'), self.lesson('06:20')]
        doc = Lesson(card.render_course(blobs))
        anchors = [attrs['href'] for tag, attrs in doc.tags
                   if tag == 'a' and attrs['href'].startswith('#chapter-') and '-file-' not in attrs['href']]
        self.assertEqual(anchors, ['#chapter-1', '#chapter-2', '#chapter-3'])
        self.assertEqual([package.read(value) for value in doc.parts['textarea']], blobs)
        for i, blob in enumerate(blobs, 1):
            prefix = f'chapter-{i}'
            self.assertNotIn('hidden', doc.ids[prefix])
            self.assertIn(prefix + '-copy-link', doc.ids)
            self.assertIn(prefix + '-tabs', doc.ids)
            self.assertIn(prefix + '-file-0', doc.ids)
            self.assertEqual(doc.ids[prefix + '-tab-0']['href'], '#' + prefix + '-file-0')
            download = doc.ids[prefix + '-download']
            self.assertNotIn('hidden', download)
            self.assertEqual(base64.b64decode(download['href'].split(',', 1)[1], validate=True), blob)
            self.assertIn(hashlib.sha256(blob).hexdigest(), doc.parts['code'])

    def test_large_chapter_keeps_others_copyable(self):
        blobs = [self.lesson('First'), self.lesson('Second', text=b'x' * 7000)]
        doc = Lesson(card.render_course(blobs))
        self.assertIn('chapter-1-copy-link', doc.ids)
        self.assertNotIn('chapter-2-copy-link', doc.ids)
        self.assertIn('chapter-2-download', doc.ids)
        self.assertEqual(doc.parts['textarea'], [package.link(blobs[0])])

    def test_hostile_chapter_content_and_csp(self):
        label = '</bdi><script>bad()</script>'
        title = '</title><iframe src=x>'
        data = b'</code><img onerror="bad()">'
        doc = Lesson(card.render_course([self.lesson('00:00', title), self.lesson(label, title, data)]))
        self.assertIn(label, doc.parts['bdi'])
        self.assertIn(data.decode(), doc.parts['code'])
        for tag, attrs in doc.tags:
            self.assertNotIn(tag, ('img', 'iframe', 'link', 'base', 'form', 'object'))
            self.assertNotIn('src', attrs)
            self.assertFalse(any(k.startswith('on') for k in attrs))
            if 'href' in attrs:
                self.assertTrue(attrs['href'].startswith(('#chapter-', 'data:application/octet-stream;base64,')))
        self.assertIn("default-src 'none'", doc.policy)
        self.assertNotIn('unsafe-', doc.policy)
        for tag in ('script', 'style'):
            content, = doc.parts[tag]
            self.assertNotIn('bad()', content)
            digest = base64.b64encode(hashlib.sha256(content.encode()).digest()).decode()
            self.assertIn(f"{tag}-src 'sha256-{digest}'", doc.policy)

    def test_chapter_limits_and_metadata(self):
        valid = [self.lesson(str(i)) for i in range(12)]
        self.assertIn('chapter-12-download', Lesson(card.render_course(valid)).ids)
        intro = valid[0]
        for bad in ([], [intro], valid + [self.lesson('13')], [intro, b'bad'],
                    [intro, self.lesson('')], [intro, self.lesson('  ')], [intro, intro],
                    [intro, self.lesson(' 0 ')], [intro, self.lesson('1', 'Other course')]):
            with self.subTest(count=len(bad)), self.assertRaises(ValueError):
                card.render_course(bad)

    def test_limit_counts_whole_packages(self):
        files = {f'{i}.txt': b'a' * package.MAX_FILE for i in range(4)}
        blobs = [package.pack('Course', str(i), files) for i in range(2)]
        with self.assertRaisesRegex(ValueError, '2 MiB'):
            card.render_course(blobs)


if __name__ == '__main__':
    unittest.main()
