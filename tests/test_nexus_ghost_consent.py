"""Permission protocol tests with fake pipes only. Never launch Tk, PowerShell or a microphone."""
import base64
import io
import json
from pathlib import Path
import subprocess
import sys
import threading
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import nexus_ghost_consent as consent

PIXEL = base64.b64decode('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=')


def process(data=b'', status=0, running=False):
    proc = Mock()
    proc.stdin = Mock()
    proc.stdout = io.BytesIO(data)
    proc.poll.return_value = None if running else status
    proc.wait.return_value = proc.returncode = status
    return proc


class ConsentTest(unittest.TestCase):
    def setUp(self):
        self.cancel = threading.Event()
        spawn = patch.object(consent, '_start')
        voice = patch.object(consent, '_recognizer')
        self.start = spawn.start()
        self.worker = voice.start()
        self.addCleanup(spawn.stop)
        self.addCleanup(voice.stop)

    def test_screen_requires_positive_approval_for_each_call(self):
        self.start.side_effect = [process(b'APPROVED\n'), process(status=2)]
        self.assertEqual(consent.request('screen', self.cancel), 'yes')
        with self.assertRaises(PermissionError):
            consent.request('screen', self.cancel)
        self.worker.assert_not_called()
        self.assertEqual(self.start.call_count, 2)

    def test_pre_cancelled_or_invalid_never_opens_dialog(self):
        with self.assertRaises(ValueError):
            consent.request('bad', self.cancel)
        self.cancel.set()
        with self.assertRaises(InterruptedError):
            consent.request('voice', self.cancel)
        self.start.assert_not_called()
        self.worker.assert_not_called()

    def test_denied_or_missing_permission_never_starts_worker(self):
        self.start.side_effect = [process(status=2), process(b'APPROVED\n'), process(status=1)]
        for error in [PermissionError, RuntimeError, RuntimeError]:
            with self.assertRaises(error):
                consent.request('voice', self.cancel)
        self.worker.assert_not_called()

    def test_one_transcript_only_after_confirmation(self):
        allow = process(b'RECORD\nAPPROVED\n', running=True)
        reject = process(b'RECORD\n', status=2, running=True)
        self.start.side_effect = [allow, reject]
        self.worker.side_effect = [process(b'  show me a loop  '), process(b'cancel me')]
        self.assertEqual(consent.request('voice', self.cancel), 'show me a loop')
        allow.stdin.write.assert_called_once_with(base64.b64encode(b'show me a loop') + b'\n')
        with self.assertRaises(PermissionError):
            consent.request('voice', self.cancel)
        self.assertEqual(self.worker.call_count, 2)

    def test_cancel_during_capture_stops_both_children(self):
        self.start.return_value = prompt = process(b'RECORD\n', running=True)
        worker = process(running=True)
        def record():
            self.cancel.set()
            return worker
        self.worker.side_effect = record
        with self.assertRaises(InterruptedError):
            consent.request('voice', self.cancel)
        worker.terminate.assert_called_once()
        prompt.terminate.assert_called_once()
        prompt.stdin.write.assert_not_called()

    def test_stop_during_capture(self):
        self.start.return_value = prompt = process(b'RECORD\n')
        prompt.poll.side_effect = [None, 2, 2]
        self.worker.return_value = worker = process(running=True)
        with self.assertRaises(PermissionError):
            consent.request('voice', self.cancel)
        worker.terminate.assert_called_once()
        prompt.stdin.write.assert_not_called()

    def test_transcript_limits_no_speech_and_device_error(self):
        for result, error in [(process('न'.encode()*151), RuntimeError), (process(status=3), PermissionError),
                              (process(status=4), RuntimeError), (process(b'one\nline'), RuntimeError)]:
            self.start.return_value = process(b'RECORD\n', running=True)
            self.worker.return_value = result
            with self.assertRaises(error):
                consent.request('voice', self.cancel)
            self.start.return_value.stdin.write.assert_not_called()

    def test_deadline_and_start_failure(self):
        self.start.return_value = process(running=True)
        with patch.object(consent.time, 'monotonic', side_effect=[0, 1, 41]):
            with self.assertRaises(PermissionError):
                consent.request('screen', self.cancel)
        self.start.return_value.terminate.assert_called_once()
        self.start.side_effect = subprocess.SubprocessError
        with self.assertRaises(RuntimeError):
            consent.request('screen', self.cancel)

    def test_api_single_send_reviews_exact_data_over_stdin_only(self):
        ok = process(b'APPROVED\n')
        denied = process(status=2)
        self.start.side_effect = [ok, denied]
        fields = dict(destination='Provider / model', prompt='What is 2 + 2?', context='पहले\nनमस्ते')
        self.assertEqual(consent.request('api', self.cancel, **fields, image=PIXEL), 'yes')
        command, pipe = self.start.call_args.args
        self.assertEqual(pipe, subprocess.PIPE)
        raw, = ok.stdin.write.call_args.args
        self.assertEqual(raw.count(b'\n'), 1)
        data = json.loads(raw)
        self.assertEqual(base64.b64decode(data.pop('image')), PIXEL)
        self.assertEqual(data, fields)
        for item in [*fields.values(), base64.b64encode(PIXEL).decode()]:
            self.assertNotIn(item, ' '.join(command))
        with self.assertRaises(PermissionError):
            consent.request('api', self.cancel, **fields, image=PIXEL)
        self.worker.assert_not_called()

    def test_api_validation_fails_before_showing_misleading_review(self):
        valid = dict(destination='Provider', prompt='test')
        for invalid in (dict(prompt=''), dict(destination=''), dict(destination='ABC\nSpoof'),
                        dict(prompt='hidden\0data'), dict(prompt='x' * 4097), dict(context='x' * 65537),
                        dict(image=b'x'), dict(image=PIXEL + bytes(4 << 20)), dict(image=PIXEL[:16] + b'\xff' * 8)):
            with self.subTest(fields=list(invalid.keys())), self.assertRaises(ValueError):
                consent.request('api', self.cancel, **(valid | invalid))
        with self.assertRaises(ValueError):
            consent.request('screen', self.cancel, **valid)
        self.start.assert_not_called()

    def test_preview_displays_context_and_thumbnail_without_interpreting_text(self):
        tk = Mock()
        tk.PhotoImage.return_value.width.return_value = 1280
        tk.PhotoImage.return_value.height.return_value = 800
        inputs = dict(destination='Provider', prompt='x\u202e', context='line one\nline two', image=PIXEL)
        details = json.loads(consent._details('api', **inputs))
        consent._preview(Mock(), tk, details)
        area = tk.Text.return_value
        self.assertEqual([call.args[1] for call in area.insert.call_args_list], ['x\\u202e', inputs['context']])
        area.configure.assert_called_with(state='disabled')
        tk.PhotoImage.assert_called_once_with(data=base64.b64encode(PIXEL).decode(), format='png')
        tk.PhotoImage.return_value.subsample.assert_called_once_with(5, 5)

    def test_screen_and_voice_api_handoff_are_distinct_from_send(self):
        voice = process(b'RECORD\nAPPROVED\n', running=True)
        screen = process(b'APPROVED\n')
        self.start.side_effect = [voice, screen, process(status=2)]
        self.worker.return_value = process(b'notes kholo')
        dest = 'Provider / model'
        self.assertEqual(consent.request('voice', self.cancel, destination=dest), 'notes kholo')
        self.assertEqual(consent.request('screen', self.cancel, destination=dest), 'yes')
        for dialog in (voice, screen):
            raw, = dialog.stdin.write.call_args_list[0].args
            self.assertEqual(json.loads(raw)['destination'], dest)
            self.assertIsNone(json.loads(raw)['image'])
        with self.assertRaises(PermissionError):
            consent.request('api', self.cancel, destination=dest, prompt='notes kholo', image=PIXEL)

    def test_api_closed_pipe_does_not_approve(self):
        self.start.return_value = child = process(b'APPROVED\n', running=True)
        child.stdin.write.side_effect = BrokenPipeError()
        child.stdin.close.side_effect = BrokenPipeError()
        with self.assertRaises(PermissionError):
            consent.request('api', self.cancel, destination='Provider', prompt='hello')
        child.terminate.assert_called_once()

    def test_send_once_dialog_only_writes_approval_on_deliberate_send(self):
        details = dict(destination='Provider / model', prompt='Question', context='', image=None)
        for click, status in [('Cancel', 2), ('Send once', 0)]:
            tk = Mock()
            output = Mock(buffer=io.BytesIO())

            def choose():
                controls = {c.kwargs['text']: c.kwargs['command'] for c in tk.Button.call_args_list}
                self.assertEqual(set(controls), {'Cancel', 'Send once'})
                labels = '\n'.join(c.kwargs['text'] for c in tk.Label.call_args_list)
                self.assertIn(details['destination'], labels)
                self.assertIn('charges', labels)
                self.assertEqual(output.buffer.getvalue(), b'')
                controls[click]()

            tk.Tk.return_value.mainloop.side_effect = choose
            with patch.dict(sys.modules, {'tkinter': tk}), patch.object(sys, 'stdout', output):
                self.assertEqual(consent._dialog('api', details), status)
            self.assertEqual(output.buffer.getvalue(), b'' if status else b'APPROVED\n')

    def test_read_aloud_data_only_bounded_offline_plain_text(self):
        text = 'नमस्ते\n"$foo" <speak> words </speak>' * 40
        speaker = process()
        with patch.object(consent, '_speech', return_value=speaker) as start:
            self.assertIsNone(consent.speak(text, self.cancel))
            start.assert_called_once_with(consent._SPEAK, subprocess.PIPE)
            self.assertNotIn('$foo', consent._SPEAK)
            self.assertNotIn('SpeakSsml', consent._SPEAK)
            data, = speaker.stdin.write.call_args.args
            self.assertEqual(base64.b64decode(data).decode('utf8'), text[:700])
            self.assertEqual(data.count(b'\n'), 1)
            speaker.stdin.close.assert_called_once()

    def test_read_aloud_cancellation_and_unavailable_speaker(self):
        speaker = process(running=True)
        speaker.stdin.write.side_effect = lambda _: self.cancel.set()
        with patch.object(consent, '_speech', side_effect=[speaker, process(status=4)]) as start:
            with self.assertRaises(InterruptedError):
                consent.speak('stop', self.cancel)
            speaker.terminate.assert_called_once()
            with self.assertRaises(InterruptedError):
                consent.speak('still stopped', self.cancel)
            self.cancel.clear()
            with self.assertRaises(RuntimeError):
                consent.speak('failed', self.cancel)
            self.assertEqual(start.call_count, 2)

    def test_read_aloud_deadline_terminates_worker(self):
        speaker = process(running=True)
        with patch.object(consent, '_speech', return_value=speaker), \
             patch.object(consent.time, 'monotonic', side_effect=[0, 0, 0, 61]):
            with self.assertRaisesRegex(RuntimeError, '60 seconds'):
                consent.speak('timeout', self.cancel)
        speaker.terminate.assert_called_once()


if __name__ == '__main__':
    unittest.main()
