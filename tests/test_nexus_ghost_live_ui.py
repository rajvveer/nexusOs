"""Exercise Ghost with withdrawn controls, simulated window positions and memory pipes."""
import io
from pathlib import Path
from queue import Queue
import sys
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
try:
    import nexus_ghost_live_ui as ui
except ModuleNotFoundError as exc:
    if exc.name != 'tkinter':
        raise
    ui = None


@unittest.skipIf(ui is None, 'Tk not installed')
class LiveTest(unittest.TestCase):
    def test_frame_math_on_secondary_monitor(self):
        guest = -1600, 40, -320, 840
        work = -1920, 0, 0, 1040
        self.assertEqual(ui.anchor(guest, work, 640, 150), (-1280, 850))
        self.assertEqual(ui.anchor(guest, work, 640, 150, True), (-1280, 52))
        self.assertEqual(ui.anchor(guest, work, 640, 250), (-1280, 578))
        p = dict(x=320, y=200, width=640, height=400)
        self.assertEqual(ui.target(guest, p), (-960, 440))
        for invalid in (dict(x=640), dict(y=-1), dict(height=0), dict(x=True), dict(y='5')):
            self.assertIsNone(ui.target(guest, {**p, **invalid}))

    def test_takeover_ignores_jitter_and_bar(self):
        motion = ui.Takeover()
        guest = 0, 0, 1280, 800
        bar = 320, 620, 960, 790
        path = [(100, 100), (105, 102), (425, 500), (425, 612), (510, 680),
                (300, 400), None, (500, 100), (510, 120)]
        for step, point in enumerate(path):
            self.assertFalse(motion.moved(point, guest, bar, step * .08))
        self.assertTrue(motion.moved((510, 120), guest, bar, 1.0))

    def test_private_pipe_shutdown(self):
        for end in (b'', b'{}' * 5000, b'bad', b'\xff', b'[]', b'{"type":"close"}\n'):
            events = Queue()
            ui.read_events(io.BytesIO('{"type":"draft","text":"café"}\n'.encode() + end), events)
            self.assertEqual(events.get_nowait(), dict(type='draft', text='café'))
            self.assertEqual(events.get_nowait(), dict(type='close'))
            self.assertTrue(events.empty())
        with patch.object(sys, 'stdout') as stdout:
            stdout.buffer = io.BytesIO()
            ui.emit(dict(type='draft', text='café'))
            self.assertEqual(stdout.buffer.getvalue(), '{"type": "draft", "text": "café"}\n'.encode())


@unittest.skipIf(ui is None, 'Tk not installed')
class BarTest(unittest.TestCase):
    def setUp(self):
        try:
            self.root = ui.tk.Tk()
        except ui.tk.TclError as exc:
            self.skipTest(str(exc))
        self.root.withdraw()
        self.addCleanup(self.root.destroy)
        self.errors, self.messages = [], []
        self.root.report_callback_exception = lambda *exc: self.errors.append(exc)
        self.windows = Mock()
        self.windows.frame.return_value = ((0, 0, 1280, 800), (0, 0, 1600, 1040), True)
        self.bar = ui.Bar(self.root, self.windows, self.messages.append)
        self.addCleanup(self.check_hidden)

    def check_hidden(self):
        self.root.update_idletasks()
        self.assertFalse(self.errors)
        self.assertFalse(self.root.winfo_ismapped())
        self.assertFalse(self.bar.ring.winfo_ismapped())

    def ready(self, cloud=True):
        self.bar.receive(dict(type='ready', model='Groq / test' if cloud else 'Local only', cloud=cloud))
        self.root.update_idletasks()

    def test_disclosure_run_and_steer(self):
        b = self.bar
        b.entry.insert(0, '  Café  ')
        b.run()
        b.voice_btn.invoke()
        self.assertEqual(self.messages, [])
        self.ready()
        for text in ('Run may send', 'Groq / test', '5 guest frames', '30s', 'API charges'):
            self.assertIn(text, b.consent['text'])
        self.assertLessEqual(self.root.winfo_reqwidth(), ui.WIDTH)
        self.assertEqual(self.messages, [])
        b.run_btn.invoke()
        self.assertEqual(self.messages, [dict(type='run', prompt='Café', fast=True)])
        self.assertEqual(b.entry.get(), '')
        self.assertEqual(b.run_btn['text'], 'Steer')
        b.receive(dict(type='status', text='Opening Files', busy=True))
        self.assertEqual(b.status['text'], 'Opening Files')
        b.voice_btn.invoke()
        speeds = {widget['text']: widget for widget in b.read_aloud.master.winfo_children()
                  if isinstance(widget, ui.tk.Radiobutton)}
        speeds['Normal'].invoke()
        b.entry.insert(0, 'Try Notes')
        b.run_btn.invoke()
        self.assertEqual(self.messages[1:], [dict(type='run', prompt='Try Notes', fast=False)])
        speeds['Fast'].invoke()
        self.assertTrue(b.fast.get())
        b.stop_btn.invoke()
        b.stop()
        b.entry.insert(0, 'race')
        b.run()
        self.assertEqual(self.messages[2:], [dict(type='stop')])
        b.receive(dict(type='status', text='Stopped', busy=False))
        self.assertEqual(b.run_btn['text'], 'Run')
        b.close()
        b.close()
        self.assertEqual(self.messages[3:], [dict(type='close')])

    def test_voice_produces_editable_draft_only(self):
        self.ready(cloud=False)
        b = self.bar
        self.assertIn('Local only', b.consent['text'])
        self.assertNotIn('API charges', b.consent['text'])
        self.assertEqual(b.voice_btn['text'], 'Dictate')
        self.assertIn('Dictate records once', b.consent['text'])
        b.voice_btn.invoke()
        b.voice_btn.invoke()
        self.assertEqual(b.run_btn['state'], 'disabled')
        b.follow()
        self.windows.cursor.assert_not_called()
        b.receive(dict(type='draft', text='open'))
        b.run()
        b.receive(dict(type='status', text='Review before running', busy=False))
        self.assertEqual(self.messages, [dict(type='voice')])
        self.assertEqual(b.entry.get(), 'open')
        b.entry.insert('end', ' settings')
        b.run_btn.invoke()
        self.assertEqual(self.messages[-1], dict(type='run', prompt='open settings', fast=True))

    def test_read_aloud_requires_explicit_selection(self):
        self.ready()
        b = self.bar
        self.assertFalse(b.speak.get())
        self.assertEqual(b.read_aloud['text'], 'Read aloud')
        b.read_aloud.invoke()
        b.voice_btn.invoke()
        b.receive(dict(type='draft', text='Ask what is open'))
        b.receive(dict(type='status', text='Review before running', busy=False))
        self.assertEqual(self.messages, [dict(type='voice')])
        b.run_btn.invoke()
        self.assertEqual(self.messages[-1], dict(type='run', prompt='Ask what is open', fast=True, speak=True))
        b.read_aloud.invoke()
        b.entry.insert(0, 'Ask about Notes')
        b.run_btn.invoke()
        self.assertEqual(self.messages[-1], dict(type='run', prompt='Ask about Notes', fast=True))

    def test_streamed_answers_fit_and_collapse(self):
        b = self.bar
        b.receive(dict(type='ready', model='Groq / qwen/qwen3.8-27b', cloud=True))
        b.receive(('shortcut', True))
        b.move()
        self.root.update_idletasks()
        self.assertIn('Ask', b.hint['text'])
        # A withdrawn entry has no actual width. Compute the space its row allocates.
        extra = ui.WIDTH - 26 - b.entry.master.winfo_reqwidth()
        self.assertLessEqual(b.hint.winfo_reqwidth() + 14, b.entry.winfo_reqwidth() + extra)
        height = self.root.winfo_reqheight()
        for count in (50, 370, 620, 650):
            b.receive(dict(type='status', text='W' * count, busy=True))
            self.root.update_idletasks()
            self.assertEqual(b.status['text'], 'W' * min(count, 620))
            self.assertLessEqual(self.root.winfo_reqwidth(), ui.WIDTH)
        self.assertGreater(self.root.winfo_reqheight(), height)
        b.receive(dict(type='status', text='A\n' * 310, busy=False))
        self.root.update_idletasks()
        self.assertLess(self.root.winfo_reqheight(), 480)
        b.receive(dict(type='status', text='Ready', busy=False))
        self.root.update_idletasks()
        self.assertEqual(self.root.winfo_reqheight(), height)

    def test_input_validation_and_pipe_failure(self):
        self.ready()
        b = self.bar
        for invalid in ('', '  ', 'bad\nrequest', 'a' * 321):
            b.entry.delete(0, 'end')
            b.entry.insert(0, invalid)
            b.run_btn.invoke()
        self.assertEqual(self.messages, [])
        b.entry.delete(0, 'end')
        b.entry.insert(0, 'α' * 320)
        b.send = Mock(side_effect=BrokenPipeError())
        b.run()
        self.assertTrue(b.closed.is_set())
        b.send.assert_called_once()

    def test_focus_scoped_monitoring_marker_and_shortcut(self):
        self.ready()
        b = self.bar
        b.follow()
        self.windows.cursor.assert_not_called()
        b.receive(dict(type='status', text='Working', busy=True))
        self.windows.cursor.return_value = 60, 90
        b.follow()
        self.windows.cursor.assert_called_once()
        b.receive(dict(type='point', x=320, y=200, width=640, height=400))
        guest, work, _ = self.windows.frame.return_value
        self.windows.frame.return_value = guest, work, False
        b.follow()
        self.assertEqual(self.windows.cursor.call_count, 2)
        self.windows.show.assert_called_with(b.ring, 620, 380, 40, 40, marker=True)
        self.windows.frame.return_value = None
        b.follow()
        self.assertFalse(b.visible.is_set())
        b.receive(('press', True))
        self.assertFalse(self.messages)
        self.windows.frame.return_value = guest, work, True
        b.follow()
        b.receive(('press', True))
        self.assertEqual(self.messages, [dict(type='stop')])
        b.receive(dict(type='close'))
        self.assertTrue(b.closed.is_set())
        self.assertEqual(len(self.messages), 1)

    def test_bar_moves_clear_of_marker_and_returns_to_its_dock(self):
        self.ready()
        b = self.bar
        self.windows.frame.return_value = (0, 0, 1280, 800), (0, 0, 1280, 800), False
        self.root.update_idletasks()
        b.follow()
        bottom = b.bounds
        b.receive(dict(type='status', text='Finding', busy=True))
        b.receive(dict(type='point', x=640, y=750, width=1280, height=800))
        b.receive(dict(type='status', text='Found', busy=False))
        b.follow()
        self.assertLess(b.bounds[1], bottom[1])
        self.windows.show.assert_called_with(b.ring, 620, 730, 40, 40, marker=True)
        b.clear_mark()
        b.follow()
        self.assertEqual(b.bounds, bottom)

    def test_final_point_outlasts_status_but_never_next_command(self):
        self.ready()
        b = self.bar
        point = dict(type='point', x=320, y=200, width=640, height=400)
        with patch.object(ui, 'monotonic', return_value=10) as clock:
            b.receive(dict(type='status', text='Finding Notes', busy=True))
            b.receive(point)
            b.receive(dict(type='status', text='Found Notes', busy=False))
            clock.return_value = 11.29
            b.follow()
            self.windows.show.assert_called_with(b.ring, 620, 380, 40, 40, marker=True)
            self.windows.cursor.assert_not_called()
            clock.return_value = 11.31
            b.follow()
            self.assertIsNone(b.point)
            b.receive(dict(type='status', text='Working', busy=True))
            b.receive(point)
            b.entry.insert(0, 'Try Files')
            b.run()
            self.assertIsNone(b.point)
            b.receive(point)
            b.stop()
            self.assertIsNone(b.point)
            b.receive(dict(type='status', text='Stopped', busy=False))
            b.receive(dict(type='status', text='Working', busy=True))
            b.receive(point)
            b.close()
            self.assertIsNone(b.point)


if __name__ == '__main__':
    unittest.main()
