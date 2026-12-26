"""Exercise Ghost's optional API mode with simulated HTTPS and synthetic data."""
import base64
import http.client
import io
import json
from pathlib import Path
import socket
import sys
from threading import Event
import unittest
from unittest.mock import MagicMock, Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import nexus_ghost_api as api


KEY = 'credential-for-an-offline-unit-test'
PNG = b'\x89PNG\r\n\x1a\nsynthetic'
DONE = b'data: [DONE]\r\n\r\n'


def event(text='', **options):
    delta = dict(content=text, **options)
    return b'data: ' + json.dumps({'choices': [{'delta': delta}]}).encode('ascii') + b'\r\n\r\n'


class ApiTest(unittest.TestCase):
    def setUp(self):
        self.connect = self.enterContext(patch.object(http.client, 'HTTPSConnection'))
        self.enterContext(patch.object(socket, 'create_connection', side_effect=AssertionError('Unexpected network')))
        self.model = api.ApiModel('OpenAI', 'example-model', KEY)
        self.allow = Mock(return_value='yes')

    def reply(self, data=event('OK') + DONE, status=200):
        conn = self.connect.return_value = MagicMock()
        response = conn.getresponse.return_value.__enter__.return_value
        response.status = status
        response.readline.side_effect = io.BytesIO(data).readline
        return conn

    def payload(self, conn):
        return json.loads(conn.request.call_args.kwargs['body'])

    def test_allowlisted_hosts_and_bearer_header(self):
        routes = {
            'OpenAI': ('api.openai.com', '/v1/chat/completions'),
            'OpenRouter': ('openrouter.ai', '/api/v1/chat/completions'),
            'Gemini': ('generativelanguage.googleapis.com', '/v1beta/openai/chat/completions'),
            'Groq': ('api.groq.com', '/openai/v1/chat/completions'),
        }
        for name, (host, path) in routes.items():
            with self.subTest(name=name):
                model = api.ApiModel(name, api.PROVIDERS[name], KEY)
                self.assertNotIn(KEY, repr(model))
                conn = self.reply()
                self.assertEqual(model.answer('Question', approve=self.allow), 'OK')
                self.assertEqual(self.connect.call_args.args, (host,))
                args, kwargs = conn.request.call_args
                self.assertEqual(args, ('POST', path))
                self.assertEqual(kwargs['headers']['Authorization'], 'Bearer ' + KEY)
                self.assertNotIn(KEY.encode(), kwargs['body'])
                payload = self.payload(conn)
                self.assertIs(payload['stream'], True)
                self.assertEqual(payload['model'], api.PROVIDERS[name])
                self.assertNotIn('tools', payload)
                self.assertEqual(payload['messages'][-1], {'role': 'user', 'content': 'Question'})
                self.assertEqual(self.allow.call_args.kwargs['destination'], name + ' / ' + api.PROVIDERS[name])
                self.assertNotIn(KEY, repr(self.allow.call_args))
                conn.close.assert_called_once()
        self.assertEqual(self.connect.call_count, len(routes))

    def test_groq_model_selection_happens_before_approval(self):
        model = api.ApiModel('Groq', api.PROVIDERS['Groq'], KEY)
        for visual in (False, True):
            expected = 'qwen/qwen3.8-27b' if visual else 'openai/gpt-oss-120b'
            conn = self.reply()
            model.answer('Point to Files', approve=self.allow, image=PNG if visual else None, guide=visual)
            payload = self.payload(conn)
            self.assertEqual(self.allow.call_args.kwargs['destination'], 'Groq / ' + expected)
            self.assertEqual(payload['model'], expected)
            self.assertFalse(payload['include_reasoning'])
            self.assertEqual(payload['reasoning_effort'], 'none' if visual else 'low')
            if visual:
                self.assertEqual(payload['response_format'], {'type': 'json_object'})
            self.assertNotIn(KEY.encode(), conn.request.call_args.kwargs['body'])
        with self.assertRaises(PermissionError):
            model.answer('screen', approve=lambda *args, **kw: 'no', image=PNG)
        self.assertEqual(self.connect.call_count, 2)
        self.assertEqual(api.ApiModel('Groq', 'custom', KEY).target(True), 'custom')

    def test_native_app_allowlist_matches_provider_ids(self):
        import re
        path = Path(api.__file__).with_name('aurora_ghost_engine.c')
        table = path.read_text(encoding='utf8').split('actions[] = {', 1)[1].split('};', 1)[0]
        ids = re.findall(r'^\s*\{"([a-z]+)",', table, re.MULTILINE)
        self.assertEqual(len(ids), len(set(ids)))
        self.assertEqual(tuple(ids), api.APPS)

    def test_reject_invalid_or_unapproved_calls_before_connecting(self):
        for args in [('unknown', 'model', KEY), ('Groq', '', KEY), ('Groq', 'x\n', KEY),
                     ('Gemini', 'test', 'bad\r\nkey'), ('OpenAI', 'model', ''), ('OpenRouter', 'm', 'k' * 1025)]:
            with self.assertRaises(ValueError):
                api.ApiModel(*args)
        for args in [(' ',), ('a'*4097,), ('ok', 'b'*8193), ('ok', '', b'raw'), ('ok', '', PNG + bytes(4 << 20))]:
            with self.assertRaises(ValueError):
                self.model.answer(*args, approve=self.allow)
        self.allow.assert_not_called()
        for kwargs in ({}, {'approve': Mock(return_value='no')}):
            with self.assertRaises(PermissionError):
                self.model.answer('Question', **kwargs)
        for kwargs in ({'context': 'file'}, {'image': PNG}, {'guide': True}, {'cancel': Event()}):
            with self.assertRaises(PermissionError):
                self.model.answer('Reply with OK.', **kwargs)
        self.connect.assert_not_called()

    def test_explicit_probe_does_not_send_or_update_history(self):
        self.reply(event('prior reply') + DONE)
        self.model.answer('private', approve=self.allow)
        probe = self.reply(event('probe reply') + DONE)
        self.model.answer('Reply with OK.')
        self.assertEqual(self.payload(probe)['messages'], [{'role': 'user', 'content': 'Reply with OK.'}])
        self.allow.assert_called_once()
        chat = self.reply()
        self.model.answer('next', approve=self.allow)
        self.assertIn('prior reply', self.allow.call_args.kwargs['context'])
        self.assertNotIn('probe reply', str(self.payload(chat)))
        self.model.reset()
        chat = self.reply()
        self.model.answer('fresh', approve=self.allow)
        self.assertEqual(len(self.payload(chat)['messages']), 2)
        self.assertEqual(self.allow.call_args.kwargs['context'], '')

    def test_only_approved_attachment_in_one_call(self):
        self.reply()
        self.model.answer('private', approve=self.allow)
        selected = self.reply(event('file reply') + DONE)
        self.model.answer('explain', context='lesson text', approve=self.allow)
        self.assertEqual(self.allow.call_args.kwargs['context'], 'lesson text')
        self.assertIn('lesson text', self.payload(selected)['messages'][-1]['content'])
        self.assertNotIn('private', str(self.payload(selected)['messages'][1:]))
        screen = self.reply(event('vision reply') + DONE)
        self.model.answer('describe', image=PNG, approve=self.allow)
        self.assertEqual(self.allow.call_args.kwargs['image'], PNG)
        self.assertEqual(self.allow.call_args.kwargs['context'], '')
        content = self.payload(screen)['messages'][-1]['content']
        self.assertEqual(content[1]['image_url']['url'], 'data:image/png;base64,' + base64.b64encode(PNG).decode())
        chat = self.reply()
        self.model.answer('followup', approve=self.allow)
        for sensitive in ('lesson text', 'file reply', 'vision reply', 'image/png'):
            self.assertNotIn(sensitive, str(self.payload(chat)))
            self.assertNotIn(sensitive, self.allow.call_args.kwargs['context'])

    def test_stream_preview_and_utf8_bound(self):
        previews = []
        self.reply(b': ping\n\ndata: {"choices":[]}\n\n' + event('First') + event(' part') + event('!') + DONE)
        answer = self.model.answer('hello', approve=self.allow, progress=previews.append)
        self.assertEqual(answer, 'First part!')
        self.assertIn('First', previews)
        self.reply(event('न' * 2000) + DONE)
        answer = self.model.answer('hello', approve=self.allow)
        self.assertEqual(answer, 'न' * 1024)

    def test_http_failures_no_redirects_or_body_disclosure(self):
        for code in (301, 307, 400, 401, 403, 404, 429, 503):
            conn = self.reply(event(KEY) + DONE, status=code)
            with self.assertRaisesRegex(RuntimeError, str(code)) as error:
                self.model.answer('Question', approve=self.allow)
            self.assertNotIn(KEY, str(error.exception))
            conn.request.assert_called_once()
            conn.getresponse.return_value.__enter__.return_value.readline.assert_not_called()
            conn.close.assert_called_once()
        self.assertEqual(self.connect.call_count, 8)

    def test_reject_malformed_stream_and_tool_calls(self):
        for stream in (b'data: invalid\n', b'data: {"error":"private"}\n', DONE,
                       event('incomplete'), event(tool_calls=[{'id': 'exec'}]) + DONE,
                       event(function_call={'name': 'exec'}) + DONE, b'x' * 65537,
                       (b':' + b'x'*4095 + b'\n') * 513 + event('late') + DONE):
            conn = self.reply(stream)
            with self.assertRaises(RuntimeError) as error:
                self.model.answer('Question', approve=self.allow)
            self.assertNotIn('private', str(error.exception))
            self.assertEqual(self.allow.call_args.kwargs['context'], '')
            conn.close.assert_called_once()

    def test_reflected_credential_is_withheld_even_across_tokens(self):
        previews = []
        self.reply(event('answer ') + event(KEY[:15]) + event(KEY[15:]) + DONE)
        with self.assertRaises(RuntimeError) as error:
            self.model.answer('Question', approve=self.allow, progress=previews.append)
        self.assertNotIn(KEY, str(error.exception))
        self.assertNotIn(KEY[:15], str(previews))

    def test_cancel_before_approval_after_approval_and_during_io(self):
        cancel = Event()
        cancel.set()
        with self.assertRaises(InterruptedError):
            self.model.answer('Question', approve=self.allow, cancel=cancel)
        self.allow.assert_not_called()
        cancel.clear()
        with self.assertRaises(InterruptedError):
            self.model.answer('Question', approve=lambda *a, **kw: cancel.set() or 'yes', cancel=cancel)
        self.connect.assert_not_called()
        cancel.clear()
        conn = self.reply()
        interrupted = Event()
        conn.sock.shutdown.side_effect = lambda *_: interrupted.set()

        def blocked():
            cancel.set()
            self.assertTrue(interrupted.wait(2))
            raise ConnectionResetError

        conn.getresponse.side_effect = blocked
        with self.assertRaises(InterruptedError):
            self.model.answer('Question', approve=self.allow, cancel=cancel)
        conn.sock.shutdown.assert_called_once_with(socket.SHUT_RDWR)
        conn.close.assert_called_once()
        self.reply()
        self.model.answer('retry', approve=self.allow)
        self.assertEqual(self.allow.call_args.kwargs['context'], '')


if __name__ == '__main__':
    unittest.main()
