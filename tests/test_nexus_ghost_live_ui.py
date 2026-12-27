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

    def choose(self, button):
        if self.bar.info_open:
            self.bar.more.invoke()
        if not self.bar.menu_open:
            self.bar.more.invoke()
        self.assertTrue(button.place_info(), button['text'])
        button.invoke()

    def assert_idle(self):
        b = self.bar
        self.assertEqual(b._size, (294, 44))
        self.assertEqual(self.labels(), ['Control computer'])
        self.assertTrue(b.voice_btn.place_info())
        for control in (b.entry, b.more, b.run_btn, b.stop_btn):
            self.assertFalse(control.place_info())
        images = [i for i in b.canvas.find_all() if b.canvas.type(i) == 'image']
        self.assertEqual(len(images), 1)  # Only the background, no orb.

    def assert_editor(self):
        b = self.bar
        self.root.update_idletasks()
        self.assertEqual((self.root.winfo_reqwidth(), self.root.winfo_reqheight()), (500, 66))
        self.assertEqual(self.labels(), [])
        for control in (b.entry, b.run_btn, b.voice_btn, b.more):
            self.assertTrue(control.place_info())
        self.assertFalse(b.stop_btn.place_info())

    def test_idle_click_opens_editor_and_escape_returns_to_idle(self):
        self.ready()
        b = self.bar
        b.follow()
        self.assert_idle()
        self.assertEqual(b.bounds, (493, 44, 787, 88))
        self.drag(1, 2)
        self.assert_editor()
        self.assertEqual(b.bounds, (390, 44, 890, 110))
        b.escape()
        b.follow()
        self.assert_idle()
        with patch.object(b.entry, 'focus_force') as focus:
            b.receive(('press', True))
            self.assert_editor()
            focus.assert_called_once()
        self.assertEqual(self.messages, [])

    def test_microphone_and_partial_words_stay_in_one_row_until_draft(self):
        self.ready(cloud=False)
        b = self.bar
        self.assert_idle()
        idle_blue = b.back.get(147, 22)[2]
        b.voice_btn.invoke()
        self.assertEqual(b._size, (294, 44))
        self.assertEqual(self.labels(), ['Starting mic\u2026'])
        self.assertTrue(b.stop_btn.place_info())
        self.assertFalse(b.voice_btn.place_info())
        self.assertFalse(b.entry.place_info())
        red, green, blue = b.back.get(147, 22)
        self.assertGreater(blue, max(red, green, idle_blue))
        b.receive(dict(type='mic', level=0))
        self.assertEqual(self.labels(), ['Talk or type'])
        strokes = b.canvas.find_withtag('wave')
        self.assertEqual(len(strokes), 4)
        self.assertTrue(all(b.canvas.type(i) == 'line' for i in strokes))
        words = 'open task manager'
        b.receive(dict(type='mic', words=words))
        self.assertEqual(self.labels(), [words])
        self.assertEqual(b._size, (294, 44))
        self.assertTrue(b.stop_btn.place_info())
        self.assertEqual(b.entry.get(), '')
        b.receive(dict(type='draft', text=words))
        b.receive(dict(type='status', text='Ready', busy=False))
        self.assertEqual(b.entry.get(), words)
        self.assert_editor()
        self.assertFalse(b.canvas.find_withtag('wave'))
        self.assertEqual(self.messages, [dict(type='voice')])

    def test_spoken_launch_returns_to_pill_without_editor_or_enter(self):
        self.ready()
        b = self.bar
        for name in ('Activity Monitor', 'Chrome'):
            b.voice_btn.invoke()
            b.receive(dict(type='mic', level=20))
            b.receive(dict(type='status', text='Opening ' + name, busy=False))
            self.assert_idle()
            self.assertEqual(b.entry.get(), '')
            self.assertFalse(b.canvas.find_withtag('wave'))
        self.assertEqual(self.messages, [dict(type='voice')] * 2)

    def test_normal_speed_voice_and_stop(self):
        self.ready()
        b = self.bar
        self.choose(b.normal)
        if b.menu_open:
            b.more.invoke()
        b.voice_btn.invoke()
        self.assertEqual(self.messages, [dict(type='voice', fast=False)])
        b.stop_btn.invoke()
        b.receive(dict(type='mic', words='late preview'))
        self.assertNotIn('late preview', self.labels())
        self.assertEqual(self.messages[1:], [dict(type='stop')])

    def test_menu_toggles_settings_and_opens_disclosure(self):
        self.ready()
        b = self.bar
        options = (b.normal, b.quick, b.shield, b.read_aloud, b.dock, b.shrink, b.dismiss)
        self.assertTrue(self.root.bind('<Button-3>'))
        self.assertFalse(b.menu_open)
        self.assertFalse(any(option.place_info() for option in options))
        for opened in (True, False):
            b.more.invoke()
            self.assertEqual(b.menu_open, opened)
            self.assertFalse(b.info_open)
            for option in options:
                self.assertEqual(bool(option.place_info()), opened, option['text'])
            self.assertNotIn(b.consent, self.labels())
            self.assertEqual(b.shortcut in self.labels(), opened)
        self.choose(b.shield)
        self.assertTrue(b.info_open)
        self.assertFalse(b.menu_open)
        self.assertFalse(any(option.place_info() for option in options))
        self.assertIn(b.consent, self.labels())
        self.assertIn(b.shortcut, self.labels())
        self.assertGreater(b._size[1], 66)
        b.more.invoke()
        self.assertFalse(b.info_open)
        self.assertFalse(b.menu_open)
        self.assert_idle()
        self.assertNotIn(b.consent, self.labels())
        self.assertEqual(self.messages, [])

    def test_corner_pixels_match_transparency_key(self):
        self.ready()
        b = self.bar
        if sys.platform == 'win32':
            self.assertEqual(str(self.root.attributes('-transparentcolor')), '#010203')
        for state in ('idle', 'editor', 'menu', 'privacy', 'compact'):
            if state == 'editor':
                b.restore()
            elif state == 'menu':
                b.more.invoke()
            elif state == 'privacy':
                self.choose(b.shield)
            elif state == 'compact':
                self.choose(b.shrink)
            with self.subTest(state=state):
                width, height = b._size
                self.assertEqual((b.back.width(), b.back.height()), (width, height))
                for x in (0, width - 1):
                    for y in (0, height - 1):
                        self.assertEqual(b.back.get(x, y), (1, 2, 3))
                self.assertNotEqual(b.back.get(width // 2, height // 2), (1, 2, 3))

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
        self.assertNotIn('Ready', self.labels())
        self.assertNotIn(b.consent, self.labels())
        self.assertNotIn(b.shortcut, self.labels())
        self.choose(b.shield)
        self.assertIn(b.consent, self.labels())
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
        self.assertFalse(b.info_open)
        self.assertNotIn(b.consent, self.labels())
        self.assertEqual(b.run_btn['text'], 'Steer')
        self.assertIn('new instruction', b.hint['text'])
        self.assertTrue(b.stop_btn.place_info())
        self.assertFalse(b.voice_btn.place_info())
        b.receive(dict(type='status', text='Opening Files', busy=True))
        self.assertEqual(b.status, 'Opening Files')
        self.assertIn(b.status, self.labels())
        b.voice_btn.invoke()
        self.assertEqual((b.normal['text'], b.quick['text']), ('Normal', 'Fast'))
        self.choose(b.normal)
        b.entry.insert(0, 'Try Notes')
        b.run_btn.invoke()
        self.assertEqual(self.messages[1:], [dict(type='run', prompt='Try Notes', fast=False)])
        self.choose(b.quick)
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
        self.assertIn('Mic listens once', b.consent)
        self.assertIn('opens it directly', b.consent)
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
        self.choose(b.read_aloud)
        b.voice_btn.invoke()
        b.receive(dict(type='draft', text='Ask what is open'))
        b.receive(dict(type='status', text='Review before running', busy=False))
        self.assertEqual(self.messages, [dict(type='voice')])
        b.run_btn.invoke()
        self.assertEqual(self.messages[-1], dict(type='run', prompt='Ask what is open', fast=True, speak=True))
        self.choose(b.read_aloud)
        b.entry.insert(0, 'Ask about Notes')
        b.run_btn.invoke()
        self.assertEqual(self.messages[-1], dict(type='run', prompt='Ask about Notes', fast=True))

    def test_streamed_answers_fit_and_collapse(self):
        b = self.bar
        b.receive(dict(type='ready', model='Groq / qwen/qwen3.8-27b', cloud=True))
        b.receive(('shortcut', True))
        b.restore()
        self.choose(b.dock)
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
        b.receive(dict(type='status', text='Files is open.', busy=False))
        self.assertIn('Files is open.', self.labels())
        self.assertTrue(b.clear_reply.place_info())
        b.entry.insert(0, 'Try Notes')
        b.clear_reply.invoke()
        self.assertEqual(b.entry.get(), 'Try Notes')
        self.assertEqual(self.labels(), [])
        self.assertFalse(b.clear_reply.place_info())
        b.receive(dict(type='status', text='Ready', busy=False))
        self.root.update_idletasks()
        self.assertEqual(self.root.winfo_reqheight(), height)

    def test_collapse_and_expand_preserve_draft_and_options(self):
        self.ready()
        b = self.bar
        b.restore()
        b.follow()
        full = b.bounds
        b.entry.insert(0, 'A draft for later')
        self.choose(b.read_aloud)
        self.choose(b.normal)
        self.choose(b.shrink)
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
        self.choose(b.shrink)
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
        self.choose(b.shield)
        self.assertIn('Ctrl+Shift+J', self.labels())
        self.choose(b.shrink)
        with patch.object(b.entry, 'focus_force') as focus:
            b.receive(('press', True))
            self.assertFalse(b.compact)
            self.assert_editor()
            focus.assert_called_once()
            self.assertFalse(self.messages)
            b.receive(('shortcut', False))
            self.choose(b.shield)
            self.assertIn('Esc to stop', self.labels())
            b.receive(('shortcut', True))
            b.voice_btn.invoke()
            self.choose(b.shrink)
            self.assertIn('Listening', self.labels())
            b.receive(('press', True))
            self.assertTrue(b.compact)
            focus.assert_called_once()
        self.assertEqual(self.messages, [dict(type='voice'), dict(type='stop')])

    def drag(self, dx, dy):
        b = self.bar
        x, y = b.bounds[:2]
        start = SimpleNamespace(x=25, y=24, x_root=x+25, y_root=y+24)
        end = SimpleNamespace(x=25+dx, y=24+dy, x_root=start.x_root+dx, y_root=start.y_root+dy)
        b.begin_drag(start)
        b.drag(end)
        b.end_drag(end)
        b.follow()

    def test_drag_and_reset_dock(self):
        self.ready()
        b = self.bar
        b.restore()
        b.follow()
        top = b.bounds
        self.assertTrue(b.top)
        self.assertEqual(b.dock['text'], 'Move down')
        self.assertEqual(top, (390, 44, 890, 110))
        self.drag(1, 2)
        self.assertTrue(b.compact)
        b.expand.invoke()
        b.follow()
        self.assertEqual(b.bounds, top)
        self.drag(-40, 80)
        self.assertEqual(b.bounds[:2], (top[0]-40, top[1]+80))
        self.choose(b.dock)
        b.follow()
        self.assertFalse(b.top)
        self.assertEqual(b.bounds[0], top[0])
        self.assertGreater(b.bounds[1], top[1]+80)
        self.assertEqual(b.dock['text'], 'Move up')
        self.drag(40, -50)
        b.double(SimpleNamespace(x=25, y=24))
        b.follow()
        self.assertEqual(b.bounds, top)
        self.assertEqual(b.dock['text'], 'Move down')

    def test_reply_opens_away_from_docked_input(self):
        self.ready()
        b = self.bar
        b.restore()
        idle_y = int(b.entry.place_info()['y'])
        b.receive(dict(type='status', text='Files is open.', busy=False))
        self.assertEqual(int(b.entry.place_info()['y']), idle_y)
        self.choose(b.dock)
        self.assertGreater(int(b.entry.place_info()['y']), idle_y)
        b.double(SimpleNamespace(x=25, y=24))
        self.assertEqual(int(b.entry.place_info()['y']), idle_y)
        self.assertIn('Files is open.', self.labels())

    def test_compact_drag_moves_bar_without_expanding_it(self):
        self.ready()
        b = self.bar
        b.restore()
        b.follow()
        self.choose(b.shrink)
        b.follow()
        left, _, right, bottom = b.bounds
        self.drag(50, 60)
        self.assertTrue(b.compact)
        self.drag(0, 0)
        self.assertFalse(b.compact)
        # A manually dragged bar retains its bottom center across size changes.
        self.assertEqual((b.bounds[0] + b.bounds[2]) // 2, (left + right) // 2 + 50)
        self.assertEqual(b.bounds[3], bottom + 60)
        self.assertFalse(self.messages)

    def test_input_validation_and_pipe_failure(self):
        self.ready()
        b = self.bar
        b.restore()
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
        b.receive(dict(type='status', text='Found', busy=False))
        self.root.update_idletasks()
        b.follow()
        top = b.bounds
        b.receive(dict(type='status', text='Finding', busy=True))
        y = (top[1] + top[3]) // 2
        b.receive(dict(type='point', x=640, y=y, width=1280, height=800))
        b.receive(dict(type='status', text='Found', busy=False))
        b.follow()
        self.assertGreater(b.bounds[1], top[1])
        self.windows.show.assert_called_with(b.ring, 620, y - 20, 40, 40, marker=True)
        b.clear_mark()
        b.follow()
        self.assertEqual(b.bounds, top)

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
