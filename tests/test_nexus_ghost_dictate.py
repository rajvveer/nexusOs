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
