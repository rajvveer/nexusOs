"""Test the offline OCR boundary with fake child pipes, no screen capture or OCR engine."""
from io import BytesIO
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


def packet(data):
    return len(data).to_bytes(4, 'little') + data


def worker(*replies, status=None):
    child = Mock(returncode=status)
    child.poll.return_value = status
    child.stdin = BytesIO()
    child.stdout = BytesIO(b''.join(map(packet, replies)))
    return child


@unittest.skipUnless(sys.platform == 'win32', 'Windows PowerShell only')
class WorkerLaunchTest(unittest.TestCase):
    def test_hidden_fixed_command_with_only_private_pipes(self):
        with patch.object(subprocess, 'Popen') as launch:
            ocr._start()
        args, options = launch.call_args
        self.assertEqual(Path(args[0][0]).name, 'powershell.exe')
        self.assertEqual(args[0][1:], ['-NoLogo', '-NoProfile', '-NonInteractive',
                                      '-WindowStyle', 'Hidden', '-Command', ocr._OCR])
        self.assertEqual(options, dict(creationflags=subprocess.CREATE_NO_WINDOW, stdin=subprocess.PIPE,
                                       stdout=subprocess.PIPE, stderr=subprocess.DEVNULL))


class ScreenReaderTest(unittest.TestCase):
    def setUp(self):
        start = patch.object(ocr, '_start')
        self.addCleanup(start.stop)
        self.spawn = start.start()
        self.cancel = threading.Event()
        self.reader = ocr.LiveOCR()
        self.addCleanup(self.reader.close)

    def test_image_is_pipe_input_and_labels_keep_pixel_coordinates(self):
        image = PNG + b'$(not-a-command)'
        child = self.spawn.return_value = worker('[616,297] Ask Ghost\r\n[163,405] hello.py\x00\r\n'.encode())
        self.assertEqual(ocr.extract(image, self.cancel), '[616,297] Ask Ghost\n[163,405] hello.py')
        self.spawn.assert_called_once_with()
        child.terminate.assert_called_once()
        child.wait.assert_called_once_with(timeout=1)
        self.assertTrue(child.stdin.closed and child.stdout.closed)

    def test_warmup_then_separate_frames_reuse_only_one_engine(self):
        image = PNG + b'$(not-a-command)'
        other = PNG + b'\x00\r\n'
        child = self.spawn.return_value = worker(b'[1,2] One', b'[3,4] Two')
        self.reader.warmup()
        self.reader.warmup()
        self.assertEqual(child.stdin.getvalue(), b'')
        self.assertEqual(self.reader.extract(image, None), '[1,2] One')
        self.assertEqual(self.reader.extract(other, self.cancel), '[3,4] Two')
        self.assertEqual(child.stdin.getvalue(), packet(image) + packet(other))
        child.terminate.assert_not_called()
        self.reader.close()
        self.reader.close()
        child.terminate.assert_called_once()
        child.wait.assert_called_once_with(timeout=1)
        self.assertTrue(child.stdin.closed and child.stdout.closed)
        with self.assertRaises(InterruptedError):
            self.reader.extract(image, None)
        self.spawn.assert_called_once_with()

    def test_pre_cancelled_frame_closes_warm_helper_without_writing(self):
        child = self.spawn.return_value = worker()
        child.stdin = Mock()
        self.reader.warmup()
        self.cancel.set()
        with self.assertRaises(InterruptedError):
            self.reader.extract(PNG, self.cancel)
        child.stdin.write.assert_not_called()
        child.terminate.assert_called_once()
        child.wait.assert_called_once_with(timeout=1)

    def test_rejects_short_and_oversized_replies_before_reusing_engine(self):
        for raw in (b'\x01\x00', packet(b'hello')[:-1], (ocr.MAX_TEXT + 1).to_bytes(4, 'little')):
            child = self.spawn.return_value = worker()
            child.stdout = Mock(wraps=BytesIO(raw))
            with self.assertRaisesRegex(RuntimeError, 'could not read'):
                self.reader.extract(PNG, None)
            child.terminate.assert_called_once()
            child.wait.assert_called_once()
            if len(raw) <= 4:
                child.stdout.read.assert_called_once_with(4)
        self.spawn.return_value = worker(b'Fresh result')
        self.assertEqual(self.reader.extract(PNG, None), 'Fresh result')
        self.assertEqual(self.spawn.call_count, 4)

    def test_broken_pipe_is_closed_and_error_is_sanitized(self):
        child = self.spawn.return_value = worker()
        child.stdin = Mock()
        child.stdin.write.side_effect = BrokenPipeError('sensitive contents')
        with self.assertRaisesRegex(RuntimeError, '^Windows could not read this frame[.]$'):
            self.reader.extract(PNG, None)
        child.terminate.assert_called_once()
        child.wait.assert_called_once()
        child.stdin.close.assert_called_once()
        self.assertTrue(child.stdout.closed)

    def test_utf8_limit_preserves_whole_characters(self):
        # The helper truncates at MAX_TEXT bytes, possibly mid-character.
        data = ('xy' + 'न' * 4000).encode()[:ocr.MAX_TEXT]
        self.spawn.return_value = worker(data)
        result = ocr.extract(PNG, None)
        self.assertLessEqual(len(result.encode()), 7600)
        self.assertEqual(result, 'xy' + 'न' * ((7600 - 2) // 3))

    def test_bad_dimensions_size_or_format_fail_before_start(self):
        for image in (None, b'', b'\xff\xd8\xff', PNG + bytes(4 << 20),
                      PNG[:23], PNG[:16] + bytes(8), PNG[:16] + b'\xff' * 8):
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

        def block(data):
            self.cancel.set()
            release.wait(2)
            raise BrokenPipeError()

        child.stdin = Mock()
        child.stdin.write.side_effect = block
        child.terminate.side_effect = release.set
        with self.assertRaises(InterruptedError):
            ocr.extract(PNG, self.cancel.is_set)
        child.terminate.assert_called_once()
        child.wait.assert_called_once_with(timeout=1)

    def test_close_interrupts_an_active_read(self):
        reading, release = threading.Event(), threading.Event()
        child = self.spawn.return_value = worker()
        child.stdout = Mock()
        child.terminate.side_effect = release.set

        def block(size):
            reading.set()
            release.wait(2)
            return b''

        child.stdout.read.side_effect = block
        errors = []

        def extract():
            try:
                self.reader.extract(PNG, None)
            except InterruptedError as exc:
                errors.append(exc)

        thread = threading.Thread(target=extract)
        thread.start()
        self.assertTrue(reading.wait(1))
        self.reader.close()
        thread.join(1)
        self.assertFalse(thread.is_alive())
        self.assertEqual(len(errors), 1)
        child.terminate.assert_called_once()
        child.wait.assert_called_once()

    def test_deadline_forces_a_stuck_child_to_exit(self):
        release = threading.Event()
        child = self.spawn.return_value = worker(status=None)
        child.stdout = Mock()
        child.stdout.read.side_effect = lambda size: release.wait(2) and b''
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
