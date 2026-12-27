"""Bounded Ghost Live sessions with synthetic frames. No network or devices."""
import json
from pathlib import Path
import queue
import struct
import sys
from threading import Event
import unittest
from unittest.mock import MagicMock, Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import nexus_ghost as ghost
import nexus_ghost_live as live
from nexus_ghost_api import ApiModel, GROQ_TEXT, GROQ_VISION


PNG = b'\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR' + struct.pack('>II', 1920, 1080)
CLICK = dict(action='click', x=50, y=25, reason='Open Files')
POINT = dict(CLICK, action='point')


class Commands(unittest.TestCase):
    def test_task_manager_launch_requires_a_complete_request_and_app_support(self):
        for prompt in ('open task manager', 'open taskmanager', 'Open the Task Manager.',
                       'Please launch TaskManager!', 'Task manager kholo', 'taskmanager ko khol do।',
                       'Zara Task Manager open kar do.', 'open task manager, please.',
                       '  OPEN   TASK   MANAGER,  ', 'start Activity Monitor'):
            with self.subTest(prompt=prompt):
                self.assertEqual(live.direct(prompt, True), [('launch', 'monitor')])
                self.assertEqual(live.direct(prompt, False), [])
        for prompt in ('taskmanager', 'open taskmanager.exe', 'open task managers', 'do not open task manager',
                       'task manager mat kholo', 'open task manager?', 'how to open task manager',
                       'open taskmanager then kill the browser', 'open task manager, close notes'):
            self.assertEqual(live.direct(prompt, True), [], prompt)

    def test_direct_requires_complete_matching_navigation(self):
        self.assertEqual(live.direct('bhai notes kholo fir window left snap karo', True),
                         [('launch', 'notes'), ('key', 'win+left')])
        self.assertEqual(live.direct('workspace 2 and then open calculator', True),
                         [('key', 'win+2'), ('launch', 'calculator')])
        self.assertEqual(live.direct('open calculator', False), [])
        for name in live.APPS:
            self.assertEqual(live.direct('open ' + name, True), [('launch', name)])
        for prompt in ('save', 'open calculator then save file', 'workspace 1 then delete', 'click Files',
                       'ctrl+z', 'undo', 'open files and close it', 'type workspace 2', 'do not open notes',
                       ' then '.join(['open notes'] * 6)):
            self.assertEqual(live.direct(prompt, True), [], prompt)


class Session(unittest.TestCase):
    def setUp(self):
        self.enterContext(patch.dict(sys.modules, qmp_local=MagicMock()))
        self.ocr = self.enterContext(patch.object(live, 'LiveOCR')).return_value
        self.ocr.extract.return_value = '[50,25] Files'
        self.dictate = self.enterContext(patch.object(live, 'dictate', return_value='voice draft'))
        self.speak = self.enterContext(patch.object(live, 'speak'))
        self.review = self.enterContext(patch.object(live, 'review', return_value='apply'))
        self.key = self.enterContext(patch.object(live.guide, 'execute'))
        self.launch = self.enterContext(patch.object(live.guide, 'launch'))
        self.model = ApiModel('Groq', GROQ_TEXT, 'synthetic-credential')
        self.model._chat = Mock(return_value=json.dumps(CLICK))
        self.bridge = ghost.Bridge('synthetic', model=self.model, confirm=Mock(return_value='voice draft'))
        self.bridge._screen = Mock(return_value=PNG)
        self.events = []
        self.results = queue.Queue()

        def emit(event):
            self.events.append(event)
            if event['type'] == 'status' and not event['busy']:
                self.results.put(event['text'])

        self.session = live.LiveSession(self.bridge, emit, apps=True)
        self.addCleanup(self.session.close)

    def send(self, prompt):
        self.session.submit(dict(type='run', prompt=prompt, fast=True))

    def wait(self):
        return self.results.get(timeout=3)

    def test_early_bar_exit_does_not_break_desktop_shutdown(self):
        child = MagicMock()
        child.poll.return_value = 0
        child.stdin.close.side_effect = BrokenPipeError()
        child.stdout.readline.return_value = b''
        with patch.object(live.subprocess, 'Popen', return_value=child):
            with live.live_bar(self.bridge, 123) as session:
                session.worker.join(2)
                self.assertTrue(session.closed)
        child.stdin.write.assert_not_called()
        child.stdin.close.assert_called_once()
        child.stdout.close.assert_called_once()

    @unittest.skipUnless(sys.platform == 'win32', 'Windows bar only')
    def test_bar_connects_and_exits_without_a_real_guest(self):
        # An invalid PID prevents any window from appearing or registering a shortcut.
        with live.live_bar(self.bridge, 4294967295) as session:
            self.assertTrue(session.connected.wait(5))
            self.bridge._screen.assert_not_called()
        self.assertTrue(session.closed)

    def test_local_navigation_has_no_capture_or_model(self):
        self.send('workspace 3 then open calculator')
        self.assertIn('locally', self.wait())
        self.assertEqual(self.key.call_args.args[1]['value'], 'win+3')
        self.assertTrue(self.key.call_args.kwargs['fast'])
        self.assertEqual(self.launch.call_args.args[1], 'c')
        self.bridge._screen.assert_not_called()
        self.model._chat.assert_not_called()
        self.review.assert_not_called()

    def test_taskmanager_uses_the_guest_monitor_shortcut_locally(self):
        self.send('Open TaskManager.')
        self.assertIn('locally', self.wait())
        self.launch.assert_called_once()
        self.assertEqual(self.launch.call_args.args[1], 'm')
        self.bridge._screen.assert_not_called()
        self.model._chat.assert_not_called()
        self.review.assert_not_called()

    def test_point_never_clicks_and_exact_label_click_still_needs_preview(self):
        self.send('Files kaha hai')
        self.wait()
        self.assertIn(dict(type='point', x=50, y=25, width=1920, height=1080), self.events)
        self.key.assert_not_called()
        self.review.assert_not_called()
        self.review.return_value = 'stop'
        self.send('click Files')
        self.assertEqual(self.wait(), 'Stopped')
        self.key.assert_not_called()
        self.review.assert_called_once()
        self.model._chat.assert_not_called()

    def test_five_fresh_frames_with_exact_destination_and_no_history(self):
        self.model._turns.append(('private question', 'private answer'))
        self.review.return_value = 'next'
        self.send('click Missing')
        self.assertIn('Five', self.wait())
        self.assertEqual(self.bridge._screen.call_count, 5)
        self.assertEqual(self.model._chat.call_count, 5)
        self.assertEqual(self.ocr.extract.call_count, 5)
        self.assertEqual(self.review.call_count, 5)
        self.assertEqual(self.key.call_count, 5)
        for call in self.model._chat.call_args_list:
            body = call.args[0]
            self.assertEqual(body['model'], GROQ_VISION)
            self.assertIn('[50,25] Files', str(body))
            self.assertNotIn('private question', str(body))
        self.assertNotIn('synthetic-credential', str(self.events))

    def test_stop_during_network_wait_discards_late_action(self):
        started, release = Event(), Event()

        def chat(*_):
            started.set()
            release.wait(2)
            return json.dumps(CLICK)

        self.model._chat.side_effect = chat
        self.send('help me')
        self.assertTrue(started.wait(1))
        self.session.submit(dict(type='stop'))
        release.set()
        self.assertEqual(self.wait(), 'Stopped')
        self.review.assert_not_called()
        self.key.assert_not_called()

    def test_new_goal_replaces_work_in_progress(self):
        started = Event()

        def wait_for_stop(frame, step, cancel):
            started.set()
            cancel.wait(2)
            return 'apply'

        self.review.side_effect = wait_for_stop
        self.send('save file')
        self.assertTrue(started.wait(1))
        self.send('open notes')
        self.assertIn('notes', self.wait())
        self.key.assert_not_called()
        self.launch.assert_called_once()

    def test_confident_spoken_app_launch_stays_local(self):
        def hear(cancel, progress, *, on_command, on_level):
            on_level(35)
            progress('open task')
            on_command('open task manager')
            return 'open task manager'

        self.dictate.side_effect = hear
        self.session.submit(dict(type='voice', fast=False))
        self.assertEqual(self.wait(), 'Opening Activity Monitor')
        self.assertIn(dict(type='mic', level=35), self.events)
        self.assertIn(dict(type='mic', words='open task'), self.events)
        self.launch.assert_called_once()
        self.assertEqual(self.launch.call_args.args[1], 'm')
        self.assertFalse(self.launch.call_args.kwargs['fast'])
        self.assertFalse(any(e['type'] == 'draft' for e in self.events))
        self.bridge._screen.assert_not_called()
        self.model._chat.assert_not_called()

    def test_complete_spoken_launch_needs_no_confidence_callback_or_enter(self):
        for words, key in (('open task manager', 'm'), ('Open TaskManager.', 'm'),
                           ('task manager kholo', 'm'), ('open notes', 'n')):
            with self.subTest(words=words):
                self.dictate.return_value = words
                self.session.submit(dict(type='voice'))
                self.assertTrue(self.wait().startswith('Opening '))
                self.launch.assert_called_once()
                self.assertEqual(self.launch.call_args.args[1], key)
                self.launch.reset_mock()
        self.assertFalse(any(e['type'] == 'draft' for e in self.events))
        self.bridge._screen.assert_not_called()
        self.model._chat.assert_not_called()
        self.review.assert_not_called()

    def test_chrome_launch_uses_browser_shortcut_without_a_frame_or_prompt(self):
        self.session.chrome = True
        for words in ('open chrome', 'open Google Chrome.', 'browser kholo'):
            self.dictate.return_value = words
            self.session.submit(dict(type='voice'))
            self.assertEqual(self.wait(), 'Opening Chrome')
            self.key.assert_called_once()
            self.assertEqual(self.key.call_args.args[1]['value'], 'ctrl+alt+c')
            self.key.reset_mock()
        self.send('Chrome khol do')
        self.assertIn('locally', self.wait())
        self.key.assert_called_once()
        self.assertEqual(self.key.call_args.args[1]['value'], 'ctrl+alt+c')
        self.launch.assert_not_called()
        self.review.assert_not_called()
        self.model._chat.assert_not_called()
        self.bridge._screen.assert_not_called()
        self.assertFalse(any(e['type'] == 'draft' for e in self.events))

    def test_missing_chrome_is_explained_without_executing_a_partial_plan(self):
        self.dictate.return_value = 'open chrome'
        self.session.submit(dict(type='voice'))
        self.assertEqual(self.wait(), live.NO_CHROME)
        self.send('open notes then open chrome')
        self.assertEqual(self.wait(), live.NO_CHROME)
        self.launch.assert_not_called()
        self.key.assert_not_called()
        self.bridge._screen.assert_not_called()
        self.review.assert_not_called()
        self.model._chat.assert_not_called()

    def test_voice_does_not_launch_on_unsupported_desktop_or_cancelled_recording(self):
        self.session.apps = False
        self.dictate.return_value = 'open task manager'
        self.session.submit(dict(type='voice'))
        self.assertEqual(self.wait(), 'Ready')
        self.assertIn(dict(type='draft', text='open task manager'), self.events)
        self.session.apps = True

        def stopped(cancel, progress, **kwargs):
            progress('open task manager')
            cancel.set()
            return 'open task manager'

        self.dictate.side_effect = stopped
        self.session.submit(dict(type='voice'))
        self.assertEqual(self.wait(), 'Stopped')
        self.launch.assert_not_called()
        self.bridge._screen.assert_not_called()
        self.model._chat.assert_not_called()

    def test_spoken_commands_outside_one_verified_launch_stay_editable(self):
        for words, verified in (('do not open task manager', None), ('Of and extended families', None),
                                ('open task manager?', None), ('open task manager then open files', None),
                                ('open notes', 'open calculator'), ('show desktop', 'show desktop'),
                                ('open notes then open paint', 'open notes then open paint')):
            def hear(cancel, progress, *, on_command, on_level):
                if verified:
                    on_command(verified)
                return words
            self.dictate.side_effect = hear
            self.session.submit(dict(type='voice'))
            self.assertEqual(self.wait(), 'Ready')
            self.assertIn(dict(type='draft', text=words), self.events)
        self.launch.assert_not_called()
        self.key.assert_not_called()
        self.bridge._screen.assert_not_called()
        self.model._chat.assert_not_called()

    def test_voice_and_revisions_only_draft(self):
        self.session.submit(dict(type='voice'))
        self.wait()
        self.assertIn(dict(type='draft', text='voice draft'), self.events)
        self.review.return_value = ('revise', 'open notes')
        self.send('save file')
        self.wait()
        self.assertIn(dict(type='draft', text='open notes'), self.events)
        self.key.assert_not_called()
        self.launch.assert_not_called()
        self.model._chat.assert_not_called()

    def test_streamed_screen_question_never_executes_text(self):
        def stream(body, cancelled, progress):
            self.assertEqual(body['model'], GROQ_VISION)
            progress('Visible')
            return 'Visible button. ' + json.dumps(CLICK)
        self.model._chat.side_effect = stream
        self.session.submit(dict(type='run', prompt='ask what is visible', fast=True, speak=True))
        answer = self.wait()
        self.assertIn('Visible button', answer)
        self.assertIn(dict(type='status', text='Visible', busy=True), self.events)
        self.assertEqual(self.speak.call_args.args[0], answer)
        self.key.assert_not_called()
        self.review.assert_not_called()
        self.assertFalse(self.model._turns)

    def test_changed_provider_requires_restart(self):
        self.model.model = 'changed'
        self.send('help')
        self.wait()
        self.model._chat.assert_not_called()
        self.key.assert_not_called()

    def test_invalid_and_busy(self):
        for prompt in ('a' * 321, '', '\n', None, True):
            self.send(prompt)
            self.assertIn('printable', self.wait())
        with self.bridge.operation:
            self.send('open notes')
            self.assertIn('guest request', self.wait())
        self.bridge._screen.assert_not_called()
        self.launch.assert_not_called()

    def test_timer_cancels_pending_action(self):
        def slow(frame, step, cancel):
            cancel.wait(1)
            return 'apply'
        self.review.side_effect = slow
        with patch.object(live, 'SECONDS', .05):
            self.send('save file')
            self.assertIn('Time limit', self.wait())
        self.key.assert_not_called()


if __name__ == '__main__':
    unittest.main()
