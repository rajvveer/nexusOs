"""Test the offline OCR boundary with fake child pipes, no screen capture or OCR engine."""
from pathlib import Path
import subprocess
import sys
import threading
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import nexus_ghost_ocr as ocr


# Only the dimensions are needed by the parent. The child is always mocked.
PNG = b'\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR' + (1920).to_bytes(4, 'big') + (1080).to_bytes(4, 'big')


def worker(text=b'[12,34] Hello\r\n', status=0):
    child = Mock(returncode=status)
    child.poll.return_value = status
    child.communicate.return_value = (text, None)
    return child


class ScreenReaderTest(unittest.TestCase):
    def setUp(self):
        start = patch.object(ocr, '_start')
        self.addCleanup(start.stop)
        self.spawn = start.start()
        self.cancel = threading.Event()

    def test_image_is_pipe_input_and_labels_keep_pixel_coordinates(self):
        image = PNG + b'$(not-a-command)'
        child = self.spawn.return_value = worker('[616,297] Ask Ghost\r\n[163,405] hello.py\x00\r\n'.encode())
        self.assertEqual(ocr.extract(image, self.cancel), '[616,297] Ask Ghost\n[163,405] hello.py')
        self.spawn.assert_called_once_with()
        child.communicate.assert_called_once_with(input=image)
        child.terminate.assert_not_called()

    def test_utf8_limit_preserves_whole_characters(self):
        self.spawn.return_value = worker(('x' + 'न' * 4000).encode())
        result = ocr.extract(PNG, None)
        self.assertLessEqual(len(result.encode()), 7600)
        self.assertEqual(result, 'x' + 'न' * ((7600 - 1) // 3))

    def test_bad_dimensions_size_or_format_fail_before_start(self):
        for image in (None, b'', b'\xff\xd8\xff', PNG + bytes(4 << 20),
                      PNG[:16] + bytes(8), PNG[:16] + b'\xff' * 8):
            with self.assertRaises(ValueError):
                ocr.extract(image, self.cancel)
        self.spawn.assert_not_called()

    def test_pre_cancelled_event_or_predicate_never_launches(self):
        self.cancel.set()
        for check in (self.cancel, self.cancel.is_set):
            with self.assertRaises(InterruptedError):
                ocr.extract(PNG, check)
        self.spawn.assert_not_called()

    def test_no_data_or_worker_failure_are_not_sent_as_text(self):
        for child, message in [(worker(b''), 'No text'), (worker(status=3), 'language'),
                               (worker(status=1), 'could not read')]:
            self.spawn.return_value = child
            with self.assertRaisesRegex(RuntimeError, message):
                ocr.extract(PNG, self.cancel)
        self.spawn.side_effect = OSError('sensitive path')
        with self.assertRaisesRegex(RuntimeError, '^Could not start Windows screen reading.$'):
            ocr.extract(PNG, self.cancel)

    def test_cancel_during_pipe_write_terminates_worker(self):
        release = threading.Event()
        child = self.spawn.return_value = worker(status=None)

        def block(input):
            self.cancel.set()
            release.wait(2)
            return b'', None

        child.communicate.side_effect = block
        child.terminate.side_effect = release.set
        with self.assertRaises(InterruptedError):
            ocr.extract(PNG, self.cancel.is_set)
        child.terminate.assert_called_once()
        child.wait.assert_called_once_with(timeout=1)

    def test_deadline_forces_a_stuck_child_to_exit(self):
        release = threading.Event()
        child = self.spawn.return_value = worker(status=None)
        child.communicate.side_effect = lambda input: (release.wait(2) and b'', None)
        child.wait.side_effect = [subprocess.TimeoutExpired('ocr', 1), 0]
        child.kill.side_effect = release.set
        with patch.object(ocr.time, 'monotonic', side_effect=[0, 0, ocr.TIMEOUT]):
            with self.assertRaisesRegex(RuntimeError, 'timed out'):
                ocr.extract(PNG, self.cancel)
        child.terminate.assert_called_once()
        child.kill.assert_called_once()
        self.assertEqual(child.wait.call_count, 2)


if __name__ == '__main__':
    unittest.main()
