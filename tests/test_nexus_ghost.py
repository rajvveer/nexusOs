"""Ghost wire protocol, speech, permissions and Guide. No VM or real devices."""
import io
import json
from pathlib import Path
import struct
import sys
from threading import Event
import unittest
from unittest.mock import MagicMock, Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import nexus_ghost as ghost
import nexus_ghost_guide as guide

ID, SESSION = '1234567890abcdef', 'fedcba0987654321'
SIZE = (1280, 800)
PNG = b'\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR' + struct.pack('>II', *SIZE)
CLICK = dict(action='click', x=1279, y=0, reason='Open the selected app.')


def request(kind, prompt='', context='', ident=ID, session=SESSION):
    return f'NXG1 {ident} {session} {kind} {prompt.encode().hex()} {context.encode().hex()}'.encode()


class ProtocolTest(unittest.TestCase):
    def test_bounded_text_and_files(self):
        prompt, attachment = 'é'*1024, 'a'*8192
        line = request('Q', prompt, attachment)
        self.assertLessEqual(len(line), ghost.MAX_LINE)
        self.assertEqual(ghost.parse(line), (ID, SESSION, 'Q', prompt, attachment))
        self.assertEqual(ghost.parse(request('A', 'अ'*1024))[3], 'अ'*1024)
        for bad in (line + b'00', line + b'\n', request('Q', prompt + 'x'),
                    request('A', 'a'*3073), request('S', 'hi', 'file'), request('G', 'hi', 'file'),
                    request('V', 'unreviewed transcript'), request('C', 'text'), request('R', '', 'extra'),
                    request('Q', ' '), request('Q', '\0'), request('Q', 'hi', '\0'),
                    request('X'), request('Q', 'hi', ident='F'*16), request('Q', 'hi', session='short'),
                    request('Q', 'hi') + b'f', request('Q', 'hi') + b'ff'):
            with self.assertRaises(ValueError):
                ghost.parse(bad)

    def test_response_limits(self):
        wire = ghost.frame(ID, 'T', ' a\r\nb\x00\tc\x1b ' + 'अ'*2000)
        header, payload = wire.strip().rsplit(b' ', 1)
        self.assertEqual(header, f'NXA1 {ID} T'.encode())
        data = bytes.fromhex(payload.decode())
        self.assertLessEqual(len(data), 3072)
        self.assertTrue(data.decode().startswith('a\nb\tc '))
        self.assertIn(b' E ', ghost.frame(ID, 'T', '\0\x1b'))


class BridgeTest(unittest.TestCase):
    def setUp(self):
        self.enterContext(patch.dict(sys.modules, qmp_local=MagicMock()))
        self.speak = self.enterContext(patch('nexus_ghost_consent.speak'))
        self.review = self.enterContext(patch('nexus_ghost_preview.review'))
        self.confirm = Mock(return_value='yes')
        self.model = Mock(spec=ghost.LocalModel)
        self.model.answer.return_value = 'Answer'
        self.bridge = ghost.Bridge('synthetic', model=self.model, confirm=self.confirm)
        self.bridge.peer = Mock()
        self.addCleanup(self.bridge.close)
        self.cancel = Event()

    def remote(self):
        model = ghost.ApiModel('OpenAI', 'example', 'test-credential')
        model._chat = Mock(return_value='Response')
        self.bridge.model = model
        return model

    def respond(self, kind, prompt='', attachment=''):
        self.bridge._respond(ID, kind, prompt, attachment, self.cancel)
        token, packet = self.bridge.events.get_nowait()
        self.assertIs(token, self.cancel)
        prefix, ident, tag, data = packet.strip().decode().split()
        self.assertEqual((prefix, ident), ('NXA1', ID))
        return tag, bytes.fromhex(data).decode()

    def test_disabled_and_local_modes(self):
        with ghost.local_bridge(False) as disabled:
            self.assertIsNone(disabled)
        self.assertIn('name=opt/nexus/cmdline,string=nexus.ghost=1', self.bridge.options)
        self.assertEqual(self.respond('Q', 'explain', 'file'), ('T', 'Answer'))
        self.confirm.assert_not_called()
        self.assertEqual(self.model.answer.call_args.kwargs['context'], 'file')
        self.assertNotIn('approve', self.model.answer.call_args.kwargs)

    def test_screen_capture_and_api_send_need_separate_approvals(self):
        model = self.remote()
        self.confirm.side_effect = ['no', 'yes', 'no', 'yes', 'yes']
        with patch.object(self.bridge, '_screen', return_value=PNG) as capture:
            self.assertEqual(self.respond('S', 'help')[0], 'E')
            capture.assert_not_called()
            self.assertEqual(self.respond('S', 'help')[0], 'E')
            model._chat.assert_not_called()
            self.assertEqual(self.respond('S', 'help'), ('T', 'Response'))
            self.assertEqual(capture.call_count, 2)
        self.assertEqual([c.args[0] for c in self.confirm.call_args_list], ['screen', 'screen', 'api', 'screen', 'api'])
        for call in self.confirm.call_args_list:
            self.assertEqual(call.kwargs['destination'], model.destination)
        self.assertEqual(self.confirm.call_args.kwargs['image'], PNG)
        model._chat.assert_called_once()

    def test_temporary_guest_image_is_discarded_even_on_error(self):
        qmp = self.bridge.control.open.return_value.__enter__.return_value
        target = self.bridge.folder / 'frame.png'
        for data in (PNG, b'raw', PNG + bytes(4 << 20)):
            with patch.object(Path, 'open', return_value=io.BytesIO(data)), patch.object(Path, 'unlink') as unlink:
                if data == PNG:
                    self.assertEqual(self.bridge._screen(self.cancel), PNG)
                else:
                    with self.assertRaises(ValueError):
                        self.bridge._screen(self.cancel)
                qmp.command.assert_called_with('screendump', {'filename': str(target), 'format': 'png'})
                unlink.assert_called_once()

    def test_only_allowlisted_plain_api_suggestions(self):
        raw = 'Open this app?\n[[open:notes]]'
        self.model.answer.return_value = raw
        self.assertEqual(self.respond('Q', 'please help'), ('T', raw))
        model = self.remote()
        model._chat.return_value = raw
        self.assertEqual(self.respond('Q', 'please help'), ('D', 'notes\nOpen this app?'))
        self.assertEqual(self.respond('A', 'Open this app?'), ('T', 'Done'))
        self.assertEqual(self.respond('Q', 'explain', 'file'), ('T', raw))
        with patch.object(self.bridge, '_screen', return_value=PNG):
            self.assertEqual(self.respond('S', 'explain'), ('T', raw))
        for bad in (raw + ' extra', '[[open:notes]]', 'hi\n[[open:unknown]]', 'hi\n[[open:notes;ls]]'):
            model._chat.return_value = bad
            self.assertEqual(self.respond('Q', 'please help'), ('T', bad))
        self.bridge.control.open.assert_not_called()

    def test_voice_requires_review_and_readback_matches_the_last_answer(self):
        self.confirm.side_effect = ['', 'é'*226, 'open notes']
        self.assertEqual(self.respond('V')[0], 'E')
        self.assertEqual(self.respond('V')[0], 'E')
        self.assertEqual(self.respond('V'), ('U', 'open notes'))
        self.model.answer.assert_not_called()
        self.assertEqual(self.respond('A', 'open notes')[0], 'E')
        self.respond('Q', 'question')
        self.assertEqual(self.respond('A', 'other')[0], 'E')
        self.speak.assert_not_called()
        self.assertEqual(self.respond('A', 'Answer'), ('T', 'Done'))
        self.bridge.session = SESSION
        self.bridge._request(request('R'))
        self.assertEqual(self.respond('A', 'Answer')[0], 'E')
        self.speak.assert_called_once_with('Answer', self.cancel)

    def test_stop_discards_late_replies_and_previews(self):
        active = Event()

        def answer(prompt, *, cancel, progress, **kwargs):
            progress('partial')
            active.set()
            cancel.wait(2)
            progress('late')
            return 'late'

        self.model.answer.side_effect = answer
        b = self.bridge
        b._request(request('Q', 'hello'))
        self.assertTrue(active.wait(2))
        self.assertEqual(b.preview, (b.cancel, ghost.frame(ID, 'P', 'partial')))
        b._request(request('C', ident=SESSION))
        b._request(request('C', session=ID))
        self.assertFalse(b.cancel.is_set())
        b._request(request('C'))
        b.work.join(2)
        self.assertFalse(b.work.is_alive())
        self.assertTrue(b.cancel.is_set())
        self.assertIsNone(b.preview)
        self.assertIsNone(b.last_spoken)
        self.assertTrue(b.events.empty())

    def test_reassemble_fragments_and_discard_stale_results(self):
        b = self.bridge
        b.current, b.cancel = ID, self.cancel
        b.events.put((Event(), b'stale'))
        b.preview = self.cancel, b'preview'
        line = request('Q', 'hello')
        b.peer.recv.side_effect = [b'x'*8192]*3 + [b'\n' + line[:6], line[6:] + b'\n', b'']
        with patch.object(b, '_request') as accept:
            b._serve()
        accept.assert_called_once_with(line)
        b.peer.sendall.assert_called_once_with(b'preview')
        self.assertTrue(self.cancel.is_set())

    def test_groq_guide_grounds_model_in_the_exact_approved_frame(self):
        self.bridge.model = model = ghost.ApiModel('Groq', 'openai/gpt-oss-120b', 'test-credential')
        self.cancel.wait = Mock(return_value=False)
        model._chat = Mock(return_value=json.dumps(CLICK))
        self.review.return_value = 'stop'
        with (patch.object(self.bridge, '_screen', return_value=PNG) as screen,
              patch('nexus_ghost_ocr.extract', return_value='[171,45] Files') as labels,
              patch.object(guide, 'execute') as execute):
            self.respond('G', 'please indicate the file button')
        screen.assert_called_once()
        labels.assert_called_once_with(PNG, self.cancel)
        self.assertEqual([c.args[0] for c in self.confirm.call_args_list], ['screen', 'api'])
        for call in self.confirm.call_args_list:
            self.assertTrue(call.kwargs['destination'].endswith('qwen/qwen3.8-27b'))
        prompt = self.confirm.call_args.kwargs['prompt']
        self.assertIn('[171,45] Files', prompt)
        self.assertEqual(model._chat.call_args.args[0]['messages'][-1]['content'][0]['text'], prompt)
        execute.assert_not_called()

    def test_shortcut_even_in_groq_mode_stays_local_and_reviewed(self):
        self.bridge.model = model = ghost.ApiModel('Groq', 'openai/gpt-oss-120b', 'test-credential')
        model._chat = Mock()
        self.cancel.wait = Mock(return_value=False)
        self.review.return_value = 'stop'
        with patch.object(self.bridge, '_screen', return_value=PNG), patch.object(guide, 'execute') as execute:
            self.respond('G', 'workspace 2')
            execute.assert_not_called()
        self.confirm.assert_called_once()
        self.assertEqual(self.review.call_args.args[1]['value'], 'win+2')
        model._chat.assert_not_called()

    def test_guide_reviews_every_step_and_stops_on_decline(self):
        self.cancel.wait = Mock(return_value=False)
        model = self.remote()
        model._chat.return_value = json.dumps(CLICK)
        self.review.side_effect = ['next', 'cancel']
        with patch.object(self.bridge, '_screen', return_value=PNG), patch.object(guide, 'execute') as execute:
            self.assertIn('stopped', self.respond('G', 'help')[1])
            execute.assert_called_once_with(self.bridge.control, CLICK, SIZE, self.cancel)
        self.assertEqual(self.review.call_count, 2)
        self.assertEqual([c.args[0] for c in self.confirm.call_args_list], ['screen', 'api'] * 2)

    def test_revised_goal_replaces_first_step_and_needs_new_permission(self):
        self.cancel.wait = Mock(return_value=False)
        self.model.answer.return_value = json.dumps(CLICK)
        self.review.side_effect = [('revise', 'show me the menu'), 'apply']
        with patch.object(self.bridge, '_screen', return_value=PNG), patch.object(guide, 'execute') as execute:
            self.respond('G', 'previous goal')
            execute.assert_called_once()
            self.assertEqual(self.confirm.call_count, 2)
            latest = self.model.answer.call_args.args[0]
            self.assertIn('show me the menu', latest)
            self.assertNotIn('previous goal', latest)

    def test_guide_step_cap_and_invalid_output(self):
        self.cancel.wait = Mock(return_value=False)
        self.review.return_value = 'next'
        with patch.object(self.bridge, '_screen', return_value=PNG), patch.object(guide, 'execute') as execute:
            self.model.answer.return_value = 'plain text'
            self.respond('G', 'help')
            self.review.assert_not_called()
            execute.assert_not_called()
            self.model.answer.return_value = json.dumps(CLICK)
            self.respond('G', 'help')
            self.assertEqual(execute.call_count, 5)
            self.assertEqual(self.review.call_count, 5)


class GuideTest(unittest.TestCase):
    def setUp(self):
        self.control = MagicMock()
        self.qmp = self.control.open.return_value.__enter__.return_value
        self.cancel = Mock()
        self.cancel.is_set.return_value = self.cancel.wait.return_value = False

    def test_dimensions_and_strict_action_schema(self):
        self.assertEqual(guide.dimensions(PNG), SIZE)
        for bad in (PNG[:23], b'x'*24, PNG[:16] + struct.pack('>II', 0, 8), PNG[:16] + struct.pack('>II', 8, 4097)):
            with self.assertRaises(ValueError):
                guide.dimensions(bad)
        for invalid in (dict(CLICK, x=-1), dict(CLICK, x=1280), dict(CLICK, y=True), dict(CLICK, y=800),
                        dict(CLICK, extra='field'), dict(CLICK, reason='a\nb'), dict(CLICK, reason=''),
                        dict(CLICK, action='unknown'), dict(action='type', value='a\n', reason='x'),
                        dict(action='type', value='x'*121, reason='x'), dict(action='key', value='enter', reason='x'),
                        dict(action='scroll', value='left', reason='x')):
            self.assertIsNone(guide.parse_step(json.dumps(invalid), SIZE))
            with self.assertRaises(ValueError):
                guide.execute(self.control, invalid, SIZE, self.cancel)
        for passive in (dict(CLICK, action='point'), dict(action='done', reason='ready')):
            guide.execute(self.control, passive, SIZE, self.cancel)
        self.control.open.assert_not_called()

    def test_local_target_requires_a_single_exact_visible_label(self):
        with patch('nexus_ghost_ocr.extract', return_value='[28,37] Terminal\n[70,50] Notes') as ocr:
            for phrase in ('terminal kaha hai', 'show me where to click terminal', 'click on Terminal', 'terminal pe click kar'):
                step = guide.label_step(phrase, PNG, SIZE, self.cancel)
                self.assertEqual((step['x'], step['y']), (28, 37))
                self.assertEqual(step['action'], 'click' if phrase.startswith('click') or 'pe click' in phrase else 'point')
            self.assertIsNone(guide.label_step('click term', PNG, SIZE, self.cancel))
            ocr.return_value += '\n[150,30] Terminal'
            self.assertIsNone(guide.label_step('click Terminal', PNG, SIZE, self.cancel))

    def test_click_is_bounded_and_released(self):
        guide.execute(self.control, CLICK, SIZE, self.cancel)
        calls = self.qmp.command.call_args_list
        self.assertEqual([c.args[0] for c in calls], ['input-send-event'] * 3)
        move, down, up = [c.args[1]['events'] for c in calls]
        self.assertEqual([event['data']['value'] for event in move], [32767, 0])
        self.assertEqual(down, [{'type': 'btn', 'data': {'button': 'left', 'down': True}}])
        self.assertFalse(up[0]['data']['down'])

    def test_cancel_mid_typing_releases_all_keys(self):
        self.cancel.wait.return_value = True
        with self.assertRaises(InterruptedError):
            guide.execute(self.control, dict(action='type', reason='Label', value='Ab'), SIZE, self.cancel)
        pressed, released = [c.args[1]['events'] for c in self.qmp.command.call_args_list]
        self.assertEqual([e['data']['key']['data'] for e in pressed], ['shift', 'a'])
        self.assertTrue(all(e['data']['down'] for e in pressed))
        self.assertEqual([e['data']['key']['data'] for e in released], ['a', 'shift'])
        self.assertFalse(any(e['data']['down'] for e in released))


if __name__ == '__main__':
    unittest.main()
