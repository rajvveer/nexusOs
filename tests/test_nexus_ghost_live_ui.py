"""Exercise Ghost with withdrawn controls, simulated window positions and memory pipes."""
import io
from pathlib import Path
from queue import Queue
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
try:
    import nexus_ghost_live_ui as ui
    from nexus_ghost_float import FloatPosition
except ModuleNotFoundError as exc:
    if exc.name != 'tkinter':
        raise
    ui = None


@unittest.skipIf(ui is None, 'Tk not installed')
class LiveTest(unittest.TestCase):
    def test_frame_math_on_secondary_monitor(self):
        guest = -1600, 40, -320, 840
        work = -1920, 0, 0, 1040
        place = FloatPosition().place
        self.assertEqual(place(guest, work, 640, 150), (-1280, 600))
        self.assertEqual(place(guest, work, 640, 150, True), (-1280, 84))
        self.assertEqual(place(guest, work, 640, 250), (-1280, 500))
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
        self.windows.glass.opaque = True
        self.windows.frame.return_value = ((0, 0, 1280, 800), (0, 0, 1600, 1040), True)
        self.bar = ui.Bar(self.root, self.windows, self.messages.append)
        self.addCleanup(self.check_hidden)

    def check_hidden(self):
        self.root.update_idletasks()
        self.assertFalse(self.errors)
        self.assertFalse(self.root.winfo_ismapped())
        self.assertFalse(self.bar.ring.winfo_ismapped())

    def labels(self):
        canvas = self.bar.canvas
        return [canvas.itemcget(i, 'text') for i in canvas.find_all() if canvas.type(i) == 'text']

    def ready(self, cloud=True):
        self.bar.receive(dict(type='ready', model='Groq / test' if cloud else 'Local only', cloud=cloud))
        self.root.update_idletasks()

    def test_disclosure_run_and_steer(self):
        b = self.bar
        self.assertIn(b.status, self.labels())
        self.assertEqual(b.run_btn['state'], 'disabled')
        self.assertEqual(b.voice_btn['state'], 'disabled')
        b.entry.insert(0, '  Café  ')
        b.run()
        b.voice_btn.invoke()
        self.assertEqual(self.messages, [])
        self.ready()
        self.assertIn('Ready', self.labels())
        self.assertNotIn(b.consent, self.labels())
        self.assertNotIn(b.shortcut, self.labels())
        self.assertEqual(b._size, (ui.WIDTH, 122))
        b.shield.invoke()
        self.assertIn(b.consent, self.labels())
        self.assertGreater(b._size[1], 122)
        b.shield.invoke()
        self.assertEqual(b._size[1], 122)
        self.assertNotIn(b.consent, self.labels())
        self.assertEqual(b.run_btn['state'], 'normal')
        self.assertEqual(b.voice_btn['state'], 'normal')
        self.assertTrue(b.voice_btn.place_info())
        self.assertFalse(b.stop_btn.place_info())
        for text in ('Run may send', 'Groq / test', '5 guest frames', '30s', 'API charges'):
            self.assertIn(text, b.consent)
        self.assertLessEqual(self.root.winfo_reqwidth(), ui.WIDTH)
        self.assertEqual(self.messages, [])
        b.run_btn.invoke()
        self.assertEqual(self.messages, [dict(type='run', prompt='Café', fast=True)])
        self.assertEqual(b.entry.get(), '')
        self.assertEqual(b.run_btn['text'], 'Steer')
        self.assertIn('new instruction', b.hint['text'])
        self.assertTrue(b.stop_btn.place_info())
        self.assertFalse(b.voice_btn.place_info())
        b.receive(dict(type='status', text='Opening Files', busy=True))
        self.assertEqual(b.status, 'Opening Files')
        b.voice_btn.invoke()
        self.assertEqual((b.normal['text'], b.quick['text']), ('Normal', 'Fast'))
        b.normal.invoke()
        b.entry.insert(0, 'Try Notes')
        b.run_btn.invoke()
        self.assertEqual(self.messages[1:], [dict(type='run', prompt='Try Notes', fast=False)])
        b.quick.invoke()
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
        self.assertIn('Local only', b.consent)
        self.assertNotIn('API charges', b.consent)
        self.assertEqual(b.voice_btn['text'], 'Dictate')
        self.assertIn('Dictate records once', b.consent)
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
        # Tk leaves withdrawn widgets at 1x1, but the placement still has its real width.
        self.assertEqual(self.root.winfo_reqwidth(), ui.WIDTH)
        self.assertLessEqual(b.hint.winfo_reqwidth() + 14, int(b.entry.place_info()['width']))
        height = self.root.winfo_reqheight()
        for count in (50, 370, 620, 650):
            b.receive(dict(type='status', text='W' * count, busy=True))
            self.root.update_idletasks()
            self.assertEqual(b.status, 'W' * min(count, 620))
            self.assertIn(b.status, self.labels())
            self.assertLessEqual(self.root.winfo_reqwidth(), ui.WIDTH)
        self.assertGreater(self.root.winfo_reqheight(), height)
        b.receive(dict(type='status', text='A\n' * 310, busy=False))
        self.root.update_idletasks()
        self.assertLess(self.root.winfo_reqheight(), 480)
        b.receive(dict(type='status', text='Ready', busy=False))
        self.root.update_idletasks()
        self.assertEqual(self.root.winfo_reqheight(), height)

    def test_collapse_and_expand_preserve_draft_and_options(self):
        self.ready()
        b = self.bar
        b.follow()
        full = b.bounds
        b.entry.insert(0, 'A draft for later')
        b.read_aloud.invoke()
        b.normal.invoke()
        b.shrink.invoke()
        b.follow()
        self.assertTrue(b.compact)
        self.assertLess(b.bounds[2] - b.bounds[0], full[2] - full[0])
        self.assertLess(b.bounds[3] - b.bounds[1], full[3] - full[1])
        self.assertFalse(b.entry.place_info())
        self.assertFalse(b.run_btn.place_info())
        self.assertTrue(b.expand.place_info())
        self.assertFalse(b.mini_stop.place_info())
        b.run()
        self.assertFalse(self.messages)
        b.expand.invoke()
        b.follow()
        self.assertEqual(b.bounds, full)
        self.assertTrue(b.entry.place_info())
        self.assertEqual(b.entry.get(), 'A draft for later')
        self.assertNotIn(b.consent, self.labels())
        b.run_btn.invoke()
        self.assertEqual(self.messages, [dict(type='run', prompt='A draft for later',
                                              fast=False, speak=True)])

    def test_stop_while_minimized(self):
        self.ready()
        b = self.bar
        b.receive(dict(type='status', text='Opening Files', busy=True))
        b.shrink.invoke()
        self.assertIn('Working', self.labels())
        self.assertTrue(b.mini_stop.place_info())
        self.assertFalse(b.expand.place_info())
        self.assertEqual(b.mini_stop['text'], 'Stop')
        b.mini_stop.invoke()
        b.mini_stop.invoke()
        self.assertEqual(self.messages, [dict(type='stop')])
        self.assertIn('Stopping', self.labels())
        b.receive(dict(type='status', text='Stopped', busy=False))
        self.assertTrue(b.compact)
        self.assertFalse(b.mini_stop.place_info())
        self.assertTrue(b.expand.place_info())
        b.expand.invoke()
        self.assertIn('Stopped', self.labels())

    def test_shortcut_restores_idle_bar_but_stops_busy_bar(self):
        self.ready()
        b = self.bar
        b.follow()
        b.receive(('shortcut', True))
        b.shield.invoke()
        self.assertIn('Ctrl+Shift+J', self.labels())
        b.shrink.invoke()
        with patch.object(b.entry, 'focus_force') as focus:
            b.receive(('press', True))
            self.assertFalse(b.compact)
            focus.assert_called_once()
            self.assertFalse(self.messages)
            b.receive(('shortcut', False))
            b.shield.invoke()
            self.assertIn('Esc to stop', self.labels())
            b.receive(('shortcut', True))
            b.voice_btn.invoke()
            b.shrink.invoke()
            self.assertIn('Listening', self.labels())
            b.receive(('press', True))
            self.assertTrue(b.compact)
            focus.assert_called_once()
        self.assertEqual(self.messages, [dict(type='voice'), dict(type='stop')])

    def drag(self, dx, dy):
        b = self.bar
        x, y = b.bounds[:2]
        start = SimpleNamespace(y=24, x_root=x+25, y_root=y+24)
        end = SimpleNamespace(y=24, x_root=start.x_root+dx, y_root=start.y_root+dy)
        b.begin_drag(start)
        b.drag(end)
        b.end_drag(end)
        b.follow()

    def test_drag_and_reset_dock(self):
        self.ready()
        b = self.bar
        b.follow()
        bottom = b.bounds
        self.drag(1, 2)
        self.assertEqual(b.bounds, bottom)
        self.drag(-40, -80)
        self.assertEqual(b.bounds[:2], (bottom[0]-40, bottom[1]-80))
        b.dock.invoke()
        b.follow()
        self.assertEqual(b.bounds[0], bottom[0])
        self.assertLess(b.bounds[1], bottom[1]-80)
        self.assertEqual(b.dock['text'], 'Move down')
        self.drag(40, 50)
        b.double(SimpleNamespace(y=24))
        b.follow()
        self.assertEqual(b.bounds, bottom)
        self.assertEqual(b.dock['text'], 'Move up')

    def test_compact_drag_moves_bar_without_expanding_it(self):
        self.ready()
        b = self.bar
        b.follow()
        x, y = b.bounds[:2]
        b.shrink.invoke()
        b.follow()
        self.drag(50, -60)
        self.assertTrue(b.compact)
        self.drag(0, 0)
        self.assertFalse(b.compact)
        self.assertEqual(b.bounds[:2], (x+50, y-60))
        self.assertFalse(self.messages)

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
        self.windows.glass.hide.assert_called_once()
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
        y = (bottom[1] + bottom[3]) // 2
        b.receive(dict(type='point', x=640, y=y, width=1280, height=800))
        b.receive(dict(type='status', text='Found', busy=False))
        b.follow()
        self.assertLess(b.bounds[1], bottom[1])
        self.windows.show.assert_called_with(b.ring, 620, y - 20, 40, 40, marker=True)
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
