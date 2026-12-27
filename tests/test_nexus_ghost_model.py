"""Loopback adapter tests. No model server, real network or screen access is needed."""
import base64
import http.client
import json
from pathlib import Path
import socket
import sys
import threading
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import nexus_ghost_model as ghost


TEXT = 'llama3.2:3b'
VISION = 'llama3.2-vision:11b'


class ModelTest(unittest.TestCase):
    def setUp(self):
        patcher = patch.object(http.client, 'HTTPConnection')
        self.connect = patcher.start()
        self.addCleanup(patcher.stop)
        self.queue = []
        self.connect.side_effect = lambda *a, **kw: self.queue.pop(0)
        self.model = ghost.LocalModel()

    def reply(self, value, status=200):
        body = value if isinstance(value, bytes) else json.dumps(value).encode()
        conn = Mock()
        response = conn.getresponse.return_value
        response.status = status
        response.read.side_effect = lambda n: body[:n]
        self.queue.append(conn)
        return conn

    def chat(self, answer='A short reply', model=TEXT):
        tags = self.reply({'models': [{'name': model, 'model': model, 'size': 2_000_000_000}]})
        response = self.reply({'model': model, 'done': True, 'message': {'role': 'assistant', 'content': answer}})
        return tags, response

    def request(self, conn):
        args, kwargs = conn.request.call_args
        self.assertEqual(args[:2], ('POST', '/api/chat'))
        self.assertNotIn('Authorization', kwargs.get('headers', {}))
        return json.loads(kwargs['body'] if 'body' in kwargs else args[2])

    def test_direct_local_only(self):
        tags, reply = self.chat('Hello')
        self.assertEqual(self.model.answer('Bhai, hello kya hai?'), 'Hello')
        self.assertEqual([call.args for call in self.connect.call_args_list], [('127.0.0.1', 11434)] * 2)
        self.assertEqual(tags.request.call_args.args[:2], ('GET', '/api/tags'))
        payload = self.request(reply)
        self.assertEqual(payload['model'], TEXT)
        self.assertIs(payload['stream'], False)
        self.assertNotIn('tools', payload)
        self.assertIn('Hinglish', payload['messages'][0]['content'])
        self.assertEqual(payload['messages'][-1], {'role': 'user', 'content': 'Bhai, hello kya hai?'})
        for conn in tags, reply:
            conn.close.assert_called_once()
            self.assertLessEqual(conn.getresponse.return_value.read.call_args.args[0], 1024*1024)

    def test_require_exact_installed_local_model(self):
        for entry in ({'name': 'llama3.2:latest'}, {'name': VISION}, {'name': TEXT, 'model': 'remote'},
                      {'name': TEXT, 'remote_host': 'example.invalid'}, {'name': TEXT, 'remote_model': TEXT}):
            conn = self.reply({'models': [entry]})
            with self.assertRaisesRegex(RuntimeError, TEXT):
                self.model.answer('Hi')
            self.assertEqual(conn.request.call_args.args[:2], ('GET', '/api/tags'))
        self.assertEqual(self.connect.call_count, 5)

    def test_bad_replies_never_forwarded_or_executed(self):
        for data, status in [(b'ignore', 307), (b'private failure', 500), (b'not JSON', 200),
                             (b' ' * 1100000, 200), ({'error': 'private failure'}, 200),
                             ({'model': TEXT, 'done': False, 'message': {'role': 'assistant', 'content': 'partial'}}, 200),
                             ({'model': TEXT, 'done': True, 'message': {'role': 'assistant', 'content': 'run',
                                                                         'tool_calls': ['anything']}}, 200)]:
            self.reply({'models': [{'name': TEXT, 'model': TEXT, 'size': 2_000_000_000}]})
            bad = self.reply(data, status)
            with self.assertRaises(RuntimeError) as error:
                self.model.answer('Explain')
            self.assertNotIn('private failure', str(error.exception))
            bad.close.assert_called_once()
        self.assertEqual(self.connect.call_count, 14)

    def test_memory_and_reset(self):
        for index in range(5):
            _, reply = self.chat('reply ' + str(index))
            self.model.answer('query ' + str(index))
        messages = self.request(reply)['messages']
        self.assertEqual(len(messages), 8)
        self.assertEqual(messages[1], {'role': 'user', 'content': 'query 1'})
        self.assertEqual(messages[-2], {'role': 'assistant', 'content': 'reply 3'})
        self.model.reset()
        _, reply = self.chat()
        self.model.answer('new topic')
        self.assertEqual(len(self.request(reply)['messages']), 2)

    def test_attachment_for_one_call_only(self):
        image = b'\xff\xd8\xffmock'
        _, reply = self.chat('private screenshot reply', VISION)
        self.model.answer('describe screenshot', 'quoted evidence', image)
        data = self.request(reply)
        self.assertEqual(data['model'], VISION)
        self.assertEqual(data['messages'][-1]['images'], [base64.b64encode(image).decode()])
        self.assertIn('quoted evidence', data['messages'][-1]['content'])
        _, reply = self.chat('private selection reply')
        self.model.answer('describe excerpt', 'selection text')
        self.assertEqual(self.request(reply)['model'], TEXT)
        _, reply = self.chat()
        self.model.answer('what next')
        self.assertEqual(self.request(reply)['messages'][1:], [{'role': 'user', 'content': 'what next'}])

    def test_incompatible_vision_uses_only_local_screen_text(self):
        self.reply({'models': [{'name': VISION}]})
        self.reply({'error': 'unknown model architecture: mllama'}, 500)
        _, answer = self.chat('That is Fork.')
        with patch('nexus_ghost_ocr.extract', return_value='[100,50] Fork') as extract:
            result = self.model.answer('Which window?', image=b'\x89PNG\r\n\x1a\nsample')
        self.assertIn('offline OCR', result)
        self.assertIn('That is Fork.', result)
        extract.assert_called_once()
        request = self.request(answer)
        self.assertEqual(request['model'], TEXT)
        self.assertNotIn('images', request['messages'][-1])
        self.assertIn('[100,50] Fork', request['messages'][-1]['content'])
        self.assertFalse(self.model._turns)

    def test_stream_requires_local_messages(self):
        self.reply({'models': [{'name': TEXT}]})
        reply = self.reply(b'')
        def delta(text, done):
            return json.dumps(dict(model=TEXT, done=done, message=dict(role='assistant', content=text))).encode()
        reply.getresponse.return_value.readline.side_effect = [delta('A', False), delta('B', True)]
        view = []
        self.assertEqual(self.model.answer('hi', progress=view.append), 'AB')
        self.assertEqual(view, ['A'])
        self.assertTrue(self.request(reply)['stream'])

    def test_input_and_plain_utf8_limits(self):
        for args in [(' ',), ('a'*4097,), ('hi', 'x'*16385), ('hi', '', b'raw'), ('hi', '', b'\xff\xd8\xff' + bytes(4 << 20))]:
            with self.assertRaises(ValueError):
                self.model.answer(*args)
        self.connect.assert_not_called()
        self.chat('yes\x00\x1b\r\n' + 'न'*2000)
        answer = self.model.answer('hi')
        self.assertTrue(answer.startswith('yes\nन'))
        self.assertLessEqual(len(answer.encode('utf-8')), 3072)

    def test_cancel_before_and_during_request(self):
        cancel = threading.Event()
        cancel.set()
        with self.assertRaises(InterruptedError):
            self.model.answer('skip', cancel=cancel)
        self.connect.assert_not_called()
        cancel.clear()
        _, reply = self.chat()
        interrupted = threading.Event()
        reply.sock.shutdown.side_effect = lambda mode: interrupted.set()

        def wait_for_cancel():
            cancel.set()
            self.assertTrue(interrupted.wait(2))
            raise ConnectionResetError
        reply.getresponse.side_effect = wait_for_cancel
        with self.assertRaises(InterruptedError):
            self.model.answer('stop', cancel=cancel)
        reply.sock.shutdown.assert_called_once_with(socket.SHUT_RDWR)
        reply.close.assert_called_once()
        _, reply = self.chat()
        self.model.answer('try again')
        self.assertEqual(len(self.request(reply)['messages']), 2)

    def test_missing_service(self):
        self.connect.side_effect = ConnectionRefusedError
        with self.assertRaisesRegex(RuntimeError, 'Ollama'):
            self.model.answer('Hi')


if __name__ == '__main__':
    unittest.main()
