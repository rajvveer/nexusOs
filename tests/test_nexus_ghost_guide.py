"""Guide proposals and structured input packets. No devices, network, or real VM."""
import json
from pathlib import Path
import sys
import unittest
from unittest.mock import MagicMock, Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import nexus_ghost_guide as guide


SIZE = (1280, 800)
DOUBLE = dict(action='double_click', x=0, y=799, reason='Open the file')
RIGHT = dict(DOUBLE, action='right_click', reason='View the menu')
DRAG = dict(DOUBLE, action='drag', end_x=1279, end_y=0, reason='Move the window')


class ProposalTests(unittest.TestCase):
    def test_one_explicit_english_or_hinglish_shortcut(self):
        examples = {
            'left snap': 'win+left', 'window ko right snap karo!': 'win+right',
            'maximize window': 'win+up', 'restore window': 'win+down',
            'show desktop': 'win+d', 'desktop dikhao': 'win+d',
            'open launchpad': 'win', 'show all windows': 'win+w',
            'workspace 2': 'win+2', 'workspace 4 pe jao': 'win+4',
            'move window to workspace 3': 'win+shift+3', 'window ko workspace 1 par bhejo': 'win+shift+1',
            'previous workspace': 'ctrl+win+left', 'agla workspace': 'ctrl+win+right',
            'zoom in': 'ctrl+plus', 'zoom kam karo': 'ctrl+minus', 'reset zoom': 'ctrl+0',
            'magnify screen': 'win+plus', 'screen zoom out karo': 'win+minus',
            'save file': 'ctrl+s', 'file save kar do': 'ctrl+s', 'Ctrl+S dabao': 'ctrl+s',
            '  Press Win + Left.  ': 'win+left', 'Alt+Shift+Tab': 'alt+shift+tab',
        }
        for text, key in examples.items():
            with self.subTest(text=text):
                step = guide.shortcut(text)
                self.assertEqual((step['action'], step['value']), ('key', key))
                self.assertEqual(guide.parse_step(json.dumps(step), SIZE), step)

    def test_no_partial_matches_or_unlisted_keys(self):
        for text in ('save file and quit', 'what does ctrl+s do', 'do not save', 'workspace 5', 'workspace 0',
                     'workspace 2 then 4', 'save file?', 'press win+d then ctrl+s', 'press win+l'):
            self.assertIsNone(guide.shortcut(text))
        for key in ('enter', 'return', 'delete', 'backspace', 'ctrl+alt+delete', 'power', 'alt+f4', 'win+r',
                    'ctrl+alt+t', 'ctrl+v', 'ctrl+w', 'win+shift+5', 'meta_l', 'win+1\nctrl+s', 'ctrl+s,ctrl+w'):
            self.assertIsNone(guide.shortcut('press ' + key))
            self.assertIsNone(guide.parse_step(json.dumps(dict(action='key', value=key, reason='Test')), SIZE))

    def test_ocr_clicks_require_one_unambiguous_label(self):
        ocr = Mock()
        with patch.dict(sys.modules, nexus_ghost_ocr=ocr):
            ocr.extract.return_value = '[15,29] Files\n[32,51] Notes'
            for prompt, action in [('double-click Notes', 'double_click'), ('double click on Notes', 'double_click'),
                                   ('Notes pe double click karo', 'double_click'), ('right click Notes', 'right_click'),
                                   ('Notes par right-click kar', 'right_click'), ('click Notes', 'click'),
                                   ('show me where to click Notes', 'point'), ('Notes kaha hai', 'point')]:
                step = guide.label_step(prompt, b'frame', SIZE, Mock())
                self.assertEqual((step['action'], step['x'], step['y']), (action, 32, 51))
            self.assertIsNone(guide.label_step('right-click Note', b'frame', SIZE, Mock()))
            ocr.extract.return_value += '\n[7,8] Notes'
            self.assertIsNone(guide.label_step('double-click Notes', b'frame', SIZE, Mock()))

    def test_model_instructions_fit_original_budget_and_name_allowed_actions(self):
        prompt = guide.instruction('🙂' * 320, SIZE, ['double_click'] * 5)
        self.assertLessEqual(len(prompt.encode('utf8')), 4096)
        for name in ('double_click', 'right_click', 'drag', 'end_x', 'end_y', *guide.KEYS):
            self.assertIn(name, prompt)

    def test_strict_pointer_shape_and_duplicate_json_keys(self):
        for step in (DOUBLE, RIGHT, DRAG):
            self.assertEqual(guide.parse_step(json.dumps(step), SIZE), step)
        for step in (dict(DOUBLE, count=3), dict(DOUBLE, x=-1), dict(RIGHT, y=True), dict(RIGHT, end_x=4),
                     dict(DRAG, x=1.5), dict(DRAG, end_x=1280), dict(DRAG, end_y=800), dict(DRAG, end_y=False),
                     dict(DRAG, end_x=0, end_y=799), dict(DRAG, duration=2), dict(DRAG, action='click'),
                     {k: v for k, v in DRAG.items() if k != 'end_y'}):
            with self.subTest(step=step):
                self.assertIsNone(guide.parse_step(json.dumps(step), SIZE))
                control = Mock()
                with self.assertRaises(ValueError):
                    guide.execute(control, step, SIZE, Mock())
                control.open.assert_not_called()
        self.assertIsNone(guide.parse_step('{"x":45,' + json.dumps(DRAG)[1:], SIZE))


class PacketTests(unittest.TestCase):
    def setUp(self):
        self.cancel = Mock()
        self.cancel.wait.return_value = self.cancel.is_set.return_value = False
        self.control = MagicMock()
        self.send = self.control.open.return_value.__enter__.return_value.command

    def packets(self):
        packets = []
        for call in self.send.call_args_list:
            self.assertEqual(call.args[0], 'input-send-event')
            packets.append(call.args[1]['events'])
        return packets

    def buttons(self):
        return [(event['data']['button'], event['data']['down'])
                for packet in self.packets() for event in packet if event['type'] == 'btn']

    def test_distinct_mouse_buttons_and_click_counts(self):
        for step, name, count in [(DOUBLE, 'left', 2), (RIGHT, 'right', 1)]:
            self.send.reset_mock()
            guide.execute(self.control, step, SIZE, self.cancel)
            self.assertEqual(self.buttons(), [(name, True), (name, False)] * count)
            self.assertEqual([event['data']['value'] for event in self.packets()[0]], [0, 32767])
            self.assertEqual(len(self.packets()), 1 + 2 * count)

    def test_drag_holds_one_button_across_bounded_straight_motion(self):
        guide.execute(self.control, DRAG, SIZE, self.cancel)
        packets = self.packets()
        self.assertEqual(self.buttons(), [('left', True), ('left', False)])
        self.assertEqual((packets[1][0]['type'], packets[-1][0]['type']), ('btn', 'btn'))
        path = []
        for packet in [packets[0], *packets[2:-1]]:
            self.assertEqual([(e['type'], e['data']['axis']) for e in packet], [('abs', 'x'), ('abs', 'y')])
            x, y = (e['data']['value'] for e in packet)
            self.assertLessEqual(abs(x + y - 32767), 1)
            path.append((x, y))
        self.assertTrue(2 < len(path) <= 32)
        self.assertEqual((path[0], path[-1]), ((0, 32767), (32767, 0)))
        self.assertEqual(path, sorted(path))

    def test_cancel_before_or_during_input_releases_without_finishing(self):
        self.cancel.is_set.return_value = True
        with self.assertRaises(InterruptedError):
            guide.execute(self.control, DRAG, SIZE, self.cancel)
        self.control.open.assert_not_called()
        self.cancel.is_set.return_value = False
        for step, waits, name in [(DRAG, 3, 'left'), (DOUBLE, 4, 'left'), (RIGHT, 2, 'right')]:
            self.send.reset_mock()
            self.cancel.wait.side_effect = [False] * (waits - 1) + [True]
            with self.assertRaises(InterruptedError):
                guide.execute(self.control, step, SIZE, self.cancel)
            self.assertEqual(self.buttons(), [(name, True), (name, False)])
            self.assertEqual(self.packets()[-1][0]['type'], 'btn')
            self.assertLessEqual(len(self.packets()), 4)

    def test_failed_drag_motion_attempts_release(self):
        self.send.side_effect = [None, None, RuntimeError('motion failed'), None]
        with self.assertRaisesRegex(RuntimeError, 'motion failed'):
            guide.execute(self.control, DRAG, SIZE, self.cancel)
        self.assertEqual(self.buttons(), [('left', True), ('left', False)])

    def test_shortcuts_emit_only_bounded_qcodes_then_release_in_reverse(self):
        for value, keys in [('win+left', ['meta_l', 'left']), ('win+shift+3', ['meta_l', 'shift', '3']),
                            ('ctrl+win+right', ['ctrl', 'meta_l', 'right']), ('ctrl+s', ['ctrl', 's']),
                            ('ctrl+plus', ['ctrl', 'equal']), ('win+minus', ['meta_l', 'minus'])]:
            self.send.reset_mock()
            guide.execute(self.control, guide.shortcut('press ' + value), SIZE, self.cancel)
            down, up = self.packets()
            for packet, pressed, order in [(down, True, keys), (up, False, keys[::-1])]:
                self.assertEqual(packet, [{'type': 'key', 'data': {'down': pressed,
                                  'key': {'type': 'qcode', 'data': key}}} for key in order])


if __name__ == '__main__':
    unittest.main()
