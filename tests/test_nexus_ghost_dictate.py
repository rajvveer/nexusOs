"""Ghost Live dictation protocol. Only fake workers and in-memory pipes."""
import io
from pathlib import Path
import subprocess
import sys
import threading
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import nexus_ghost_dictate as voice


def packet(words, final=False):
    data = words.encode('utf8')
    return bytes([final]) + len(data).to_bytes(2, 'little') + data


def command(words):
    return packet(words, final=2)


def level(value):
    return bytes([3, 1, 0, value])


class DictationTests(unittest.TestCase):
    def setUp(self):
        self.start = self.enterContext(patch.object(voice.consent, '_speech'))
        self.cancel = threading.Event()
        self.updates = []

    def worker(self, data=b'', status=0):
        child = self.start.return_value = Mock(stdin=None, stdout=io.BytesIO(data))
        child.wait.return_value = child.poll.return_value = status
        return child

    def test_partial_revisions_are_tentative_until_a_single_final_result(self):
        prompt = 'नोट्स खोलो'
        child = self.worker(packet('नोट') * 2 + packet('नोट्स') + packet(prompt, True))
        thread = threading.current_thread()

        def update(text):
            self.assertIs(threading.current_thread(), thread)
            self.updates.append(text)

        self.assertEqual(voice.dictate(self.cancel, update), prompt)
        self.assertEqual(self.updates, ['नोट', 'नोट्स'])
        self.start.assert_called_once_with(voice._DICTATE, subprocess.DEVNULL)
        self.assertNotIn(prompt, voice._DICTATE)
        self.assertTrue(child.stdout.closed)

    def test_grammar_covers_whole_commands_and_preserves_dictation(self):
        for phrase in ('open task manager', 'open taskmanager', 'task manager kholo', 'open activity monitor',
                       'open calculator', 'notes kholo', 'desktop dikhao', 'show all windows', 'snap left'):
            self.assertIn(phrase, voice._COMMANDS)
            self.assertIn(phrase, voice._DICTATE)
        self.assertIn('DictationGrammar', voice._DICTATE)
        self.assertIn('$result.Confidence -ge 0.78', voice._DICTATE)

    def test_confident_command_notifies_once_and_returns_the_same_text(self):
        for phrase in ('open task manager', 'task manager kholo', 'show desktop'):
            self.worker(packet('open') + packet(phrase) + command(phrase))
            callback = Mock()
            result = voice.dictate(self.cancel, self.updates.append, on_command=callback)
            callback.assert_called_once_with(phrase)
            self.assertEqual(result, phrase)
        self.worker(command('open notes'))
        self.assertEqual(voice.dictate(self.cancel, self.updates.append), 'open notes')

    def test_ready_then_levels_are_separate_from_speech_and_final_command(self):
        data = level(0) + level(100) + packet('open') + level(56) + level(0) + command('open notes')
        self.worker(data)
        events = []
        result = voice.dictate(self.cancel, events.append, on_level=events.append, on_command=events.append)
        self.assertEqual(result, 'open notes')
        self.assertEqual(events, [0, 100, 'open', 56, 0, 'open notes'])
        self.worker(data)
        self.assertEqual(voice.dictate(self.cancel, self.updates.append), result)
        self.assertEqual(self.updates, ['open'])

    def test_cancel_on_ready_discards_all_later_events(self):
        child = self.worker(level(0) + level(45) + command('open notes'), status=None)
        stop = Mock(side_effect=lambda value: self.cancel.set())
        callback = Mock()
        with self.assertRaises(InterruptedError):
            voice.dictate(self.cancel, self.updates.append, on_level=stop, on_command=callback)
        stop.assert_called_once_with(0)
        callback.assert_not_called()
        child.terminate.assert_called_once()

    def test_malformed_excessive_or_late_levels_block_command(self):
        valid = command('open notes')
        callback = Mock()
        for data in (level(1) + valid, level(0) + level(101) + valid, level(0) * 103 + valid,
                     b'\3\2\0\0\0' + valid, level(0) + valid + level(45), b'\3\1\0'):
            self.worker(data)
            levels = []
            with self.assertRaises(RuntimeError):
                voice.dictate(self.cancel, self.updates.append, on_level=levels.append, on_command=callback)
            self.assertTrue(all(value == 0 for value in levels))
            self.assertLessEqual(len(levels), 102)
        callback.assert_not_called()

    def test_partial_and_ordinary_drafts_never_trigger_commands_or_guess_a_match(self):
        callback = Mock()
        for draft in ('open task manager', 'Of and extended families', 'do not open task manager', 'look outside'):
            self.worker(packet('open task manager') + packet(draft, True))
            result = voice.dictate(self.cancel, self.updates.append, on_command=callback)
            self.assertEqual(result, draft)
        callback.assert_not_called()

    def test_command_requires_valid_phrase_successful_exit_and_no_cancellation(self):
        callback = Mock()
        valid = command('open task manager')
        for data, status in [(valid, 4), (valid + valid, 0), (valid + b'bad', 0), (command('open task'), 0),
                             (command('do not open task manager'), 0), (command('open notes and quit'), 0)]:
            self.worker(data, status)
            with self.assertRaises(RuntimeError):
                voice.dictate(self.cancel, self.updates.append, on_command=callback)
        child = self.worker(valid)
        child.wait.side_effect = lambda: self.cancel.set() or 0
        with self.assertRaises(InterruptedError):
            voice.dictate(self.cancel, self.updates.append, on_command=callback)
        callback.assert_not_called()

    def test_pre_cancelled_never_starts_speech(self):
        self.cancel.set()
        with self.assertRaises(InterruptedError):
            voice.dictate(self.cancel, self.updates.append)
        self.start.assert_not_called()

    def test_cancel_on_hypothesis_discards_pending_result_and_stops_worker(self):
        child = self.worker(packet('open') + packet('open Notes', True), status=None)

        def stop(words):
            self.updates.append(words)
            self.cancel.set()

        with self.assertRaises(InterruptedError):
            voice.dictate(self.cancel, stop)
        self.assertEqual(self.updates, ['open'])
        child.terminate.assert_called_once()
        self.assertTrue(child.stdout.closed)

    def test_stalled_read_interrupted_on_stop(self):
        child = self.worker(status=None)
        release = threading.Event()

        def read(size):
            self.cancel.set()
            release.wait(1)
            return b''

        child.stdout = Mock()
        child.stdout.read.side_effect = read
        child.terminate.side_effect = release.set
        with self.assertRaises(InterruptedError):
            voice.dictate(self.cancel, self.updates.append)
        child.terminate.assert_called_once()
        child.stdout.close.assert_called_once()

    def test_eight_second_limit_stops_and_kills_unresponsive_worker(self):
        child = self.worker(status=None)
        release = threading.Event()
        child.stdout = Mock()
        child.kill.side_effect = release.set

        def read(size):
            release.wait(1)
            return b''

        child.stdout.read.side_effect = read

        def wait(timeout=None):
            if timeout:
                raise subprocess.TimeoutExpired('speech', timeout)
            return 1

        child.wait.side_effect = wait
        with patch.object(voice.time, 'monotonic', side_effect=[10, 10, 18]):
            with self.assertRaisesRegex(RuntimeError, '8 seconds'):
                voice.dictate(self.cancel, self.updates.append)
        child.terminate.assert_called_once()
        child.kill.assert_called_once()
        child.stdout.close.assert_called_once()

    def test_no_fallback_to_partial_on_silence_or_engine_error(self):
        for status, message in [(0, 'usable transcript'), (3, 'No speech'), (4, 'microphone'), (5, 'shorter')]:
            with self.subTest(status=status):
                child = self.worker(packet('partial'), status)
                with self.assertRaisesRegex(RuntimeError, message):
                    voice.dictate(self.cancel, self.updates.append)
                self.assertTrue(child.stdout.closed)

    def test_only_printable_complete_bounded_messages_reach_callbacks(self):
        limit = '🙂' * 320
        self.worker(packet(limit) + packet(limit, True))
        self.assertEqual(voice.dictate(self.cancel, self.updates.append), limit)
        self.assertEqual(self.updates, [limit])
        self.updates.clear()
        for text in ('', ' ', 'a' * 321, 'test\x00', 'hello\n', 'hi\u202e'):
            for final in (False, True):
                self.worker(packet(text, final))
                with self.assertRaises(RuntimeError):
                    voice.dictate(self.cancel, self.updates.append)
        self.assertFalse(self.updates)

    def test_reject_corrupt_or_repeated_results(self):
        for data in (b'\1', b'\2\1\0a', b'\1\1\0\xff', b'\1\3\0ab', b'\0\xff\xff',
                     packet('twice', True) * 2, packet('final', True) + packet('late')):
            child = self.worker(data)
            with self.assertRaises(RuntimeError):
                voice.dictate(self.cancel, self.updates.append)
            self.assertTrue(child.stdout.closed)
        self.assertFalse(self.updates)


if __name__ == '__main__':
    unittest.main()
