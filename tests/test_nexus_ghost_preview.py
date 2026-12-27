"""Mock the presenter, its pipes and Tk. No screen, audio, network or guest access."""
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
import nexus_ghost_preview as preview


# Header only. The mocked renderer supplies the decoded size independently.
PNG = b'\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR' + (1920).to_bytes(4, 'big') + (1080).to_bytes(4, 'big')
CLICK = dict(action='click', x=1919, y=1079, reason='Open settings')
DOUBLE = dict(CLICK, action='double_click')
RIGHT = dict(CLICK, action='right_click')
DRAG = dict(CLICK, action='drag', end_x=0, end_y=0, reason='Move the window')
TYPE = dict(action='type', value=' "hello" \n\t', reason='Insert this example')


def process(output=b'APPLY\n', status=0):
    proc = Mock(returncode=status)
    proc.poll.return_value = status
    proc.stdout = io.BytesIO(output)
    return proc


class ReviewTests(unittest.TestCase):
    def setUp(self):
        self.cancel = threading.Event()
        patcher = patch.object(consent, '_start')
        self.start = patcher.start()
        self.addCleanup(patcher.stop)

    def test_each_kind_uses_private_pipe_and_one_explicit_approval(self):
        for step in (CLICK, DOUBLE, RIGHT, DRAG, TYPE, {**CLICK, 'action': 'point'}, dict(action='done', reason='Complete'),
                     dict(action='key', value='ctrl+s', reason='Save'), dict(action='scroll', value='down', reason='Read')):
            with self.subTest(action=step['action']):
                child = self.start.return_value = process()
                self.assertEqual(preview.review(PNG, step, self.cancel), 'apply')
                args, pipe = self.start.call_args.args
                self.assertEqual(pipe, subprocess.PIPE)
                self.assertEqual(args[1:3], ['-I', '-B'])
                self.assertEqual(args[4:], ['--preview'])
                data, = child.stdin.write.call_args.args
                self.assertEqual(data.count(b'\n'), 1)
                payload = json.loads(data)
                self.assertEqual(payload['step'], step)
                self.assertEqual(base64.b64decode(payload['png']), PNG)
                self.assertEqual((payload['width'], payload['height']), (1920, 1080))
                child.stdin.close.assert_called_once()
                self.assertTrue(child.stdout.closed)
        self.assertEqual(self.start.call_count, 9)

    def test_fail_closed_on_decline_bad_exit_and_unexpected_responses(self):
        for data, status in ((b'', 2), (b'APPLY\n', 2), (b'APPLY\nAPPLY\n', 0), (b'yes', 0), (b'', 0)):
            self.start.return_value = process(data, status)
            self.assertEqual(preview.review(PNG, CLICK, self.cancel), 'stop')
        self.start.side_effect = RuntimeError('No presenter')
        self.assertEqual(preview.review(PNG, CLICK, self.cancel), 'stop')

    def test_next_only_for_actionable_steps_and_explicit_request(self):
        for step, expected in [(CLICK, 'next'), (TYPE, 'next'), ({**CLICK, 'action': 'point'}, 'stop'),
                               (dict(action='done', reason='OK'), 'stop')]:
            self.start.return_value = process(b'NEXT\n')
            self.assertEqual(preview.review(PNG, step, self.cancel), expected)

    def test_revision_accepts_explicit_new_goals_without_applying_original_step(self):
        for step, goal in [(CLICK, 'अब Notes खोलो'), (TYPE, 'Type "Stop"'), ({**CLICK, 'action': 'point'}, 'A'),
                           (dict(action='done', reason='ok'), '🙂' * 320)]:
            data = preview._revision(goal)
            self.assertLessEqual(len(data), preview.MAX_REPLY)
            self.assertEqual(json.loads(data), ['revise', goal])
            self.start.return_value = process(data)
            self.assertEqual(preview.review(PNG, step, self.cancel), ('revise', goal))
            self.assertNotIn(goal, self.start.call_args.args[0])

    def test_revision_rejects_invalid_goals_extra_actions_and_late_cancellation(self):
        for goal in ('', '   ', '\n', 'a\tb', 'hi\u202e', 'x' * 321, None, 3):
            raw = json.dumps(['revise', goal], ensure_ascii=False).encode('utf8') + b'\n'
            self.start.return_value = process(raw)
            self.assertEqual(preview.review(PNG, CLICK, self.cancel), 'stop')
        packet = preview._revision('use calculator')
        for raw in (packet + b'APPLY\n', packet * 2, packet + b' ' * preview.MAX_REPLY, b'["revise", "x", 2]\n'):
            self.start.return_value = process(raw)
            self.assertEqual(preview.review(PNG, CLICK, self.cancel), 'stop')
        self.start.return_value = child = process(packet)
        child.stdout = Mock()
        child.stdout.read.side_effect = lambda _: self.cancel.set() or packet
        self.assertEqual(preview.review(PNG, CLICK, self.cancel), 'stop')

    def test_invalid_data_never_displays_a_misleading_preview(self):
        for step in (dict(action='shell', reason='Run'), {**CLICK, 'y': 1080},
                     {**CLICK, 'x': -1}, {**CLICK, 'y': True}, {**CLICK, 'x': 1.5},
                     {**CLICK, 'value': 'extra'}, {**CLICK, 'reason': 'x' * 4097},
                     dict(DOUBLE, count=3), dict(RIGHT, end_x=7), dict(DRAG, end_x=-1),
                     dict(DRAG, end_y=1080), dict(DRAG, end_y=False), dict(DRAG, end_x=4.5),
                     dict(DRAG, end_x=1919, end_y=1079), dict(DRAG, value='extra'),
                     {k: v for k, v in DRAG.items() if k != 'end_y'},
                     {**TYPE, 'value': None}, {**TYPE, 'value': 'न'}, {**TYPE, 'value': ''}):
            self.assertEqual(preview.review(PNG, step, self.cancel), 'stop')
        for image in (None, b'', b'png', PNG + bytes(4 << 20), PNG[:16] + b'\xff' * 8):
            self.assertEqual(preview.review(image, CLICK, self.cancel), 'stop')
        self.start.assert_not_called()

    def test_cancel_before_and_during_review(self):
        self.cancel.set()
        self.assertEqual(preview.review(PNG, CLICK, self.cancel), 'stop')
        self.start.assert_not_called()
        self.cancel.clear()
        child = self.start.return_value = process()
        child.poll.return_value = None
        child.stdin.write.side_effect = lambda _: self.cancel.set()
        self.assertEqual(preview.review(PNG, CLICK, self.cancel), 'stop')
        child.terminate.assert_called_once()
        child.stdin.close.assert_called_once()

    def test_deadline_and_stuck_presenter_cleanup(self):
        child = self.start.return_value = process()
        child.poll.return_value = None
        child.wait.side_effect = [subprocess.TimeoutExpired('dialog', 1), 1]
        with patch.object(preview.time, 'monotonic', side_effect=[0, 0, 0, 0, 55]):
            self.assertEqual(preview.review(PNG, CLICK, self.cancel), 'stop')
        child.terminate.assert_called_once()
        child.kill.assert_called_once()

    def test_frame_scale_and_pixel_target_at_both_edges(self):
        self.assertEqual(preview._scale(1920, 1080, 1366, 768), 2)
        self.assertEqual(preview._scale(1280, 800, 1920, 1080), 1)
        for x, y, target, closeup in [(1919, 1079, (959, 539), (267, 107)), (0, 0, (0, 0), (1, 1))]:
            frame, tk = Mock(), Mock()
            frame.width.return_value, frame.height.return_value = 1920, 1080
            with patch.object(preview, '_mark') as mark:
                preview._show_frame(tk, Mock(), Mock(), frame, {**CLICK, 'x': x, 'y': y}, 2)
                self.assertEqual([call.args[1:] for call in mark.call_args_list], [target, closeup])
            frame.subsample.assert_called_once_with(2, 2)
            self.assertEqual(frame.tk.call.call_args.args[-3:], ('-zoom', 2, 2))

    def dialog(self, step, selection, revision=None):
        packet = json.loads(preview._packet(PNG, step))
        tk = Mock()
        root = tk.Tk.return_value
        root.winfo_screenwidth.return_value, root.winfo_screenheight.return_value = 1366, 768
        frame = tk.PhotoImage.return_value
        frame.width.return_value, frame.height.return_value = 1920, 1080
        out = Mock(buffer=io.BytesIO())

        def choose():
            buttons = {c.kwargs['text']: c.kwargs['command'] for c in tk.Button.call_args_list}
            read_only = step['action'] in ('point', 'done')
            expected = {'Close'} if read_only else {'Stop', 'Apply', 'Apply + next'}
            self.assertEqual(set(buttons), expected | {'Revise'})
            self.assertEqual(out.buffer.getvalue(), b'')
            self.assertEqual(root.after.call_args.args[0], 55000)
            self.assertIn('Model explanation', [c.kwargs.get('text') for c in tk.Label.call_args_list])
            if revision is not None:
                previous = len(tk.Button.call_args_list)
                buttons['Revise']()
                tk.Entry.return_value.get.return_value = revision
                tk.Entry.return_value.bind.assert_not_called()
                buttons['Close' if read_only else 'Apply']()  # Even a stale callback must not approve.
                self.assertEqual(out.buffer.getvalue(), b'')
                buttons = {c.kwargs['text']: c.kwargs['command'] for c in tk.Button.call_args_list[previous:]}
                self.assertEqual(set(buttons), {'Use goal', 'Stop'})
                if selection == 'invalid':
                    buttons['Use goal']()
                    self.assertEqual(out.buffer.getvalue(), b'')
                    buttons['Stop']()
                    return
            if selection == 'escape':
                root.bind.call_args.args[1](None)
            elif selection == 'timeout':
                root.after.call_args.args[1]()
            elif selection == 'dismiss':
                root.protocol.call_args.args[1]()
            else:
                buttons[selection]()

        root.mainloop.side_effect = choose
        with patch.dict(sys.modules, {'tkinter': tk}), patch.object(sys, 'stdout', out):
            status = preview._dialog(packet)
        approved = selection in ('Apply', 'Close', 'Apply + next', 'Use goal')
        self.assertEqual(status, 0 if approved else 2)
        reply = b'NEXT\n' if selection == 'Apply + next' else b'APPLY\n'
        if selection == 'Use goal':
            reply = preview._revision(revision)
        self.assertEqual(out.buffer.getvalue(), reply if approved else b'')
        return tk

    def test_stop_escape_close_and_timeout_never_apply(self):
        for action in ('Stop', 'escape', 'dismiss', 'timeout'):
            tk = self.dialog(CLICK, action)
            tk.Button.return_value.focus_set.assert_called_once()

    def test_each_gesture_is_named_before_explicit_approval_and_can_be_skipped(self):
        for step, title in [(DOUBLE, 'Double-click'), (RIGHT, 'Right-click'), (DRAG, 'Drag with left button')]:
            tk = self.dialog(step, 'Apply')
            self.assertIn(title, [c.kwargs.get('text') for c in tk.Label.call_args_list])
            self.dialog(step, 'Stop')
            self.dialog(step, 'Use goal', 'Show desktop')

    def test_drag_arrow_and_two_edge_closeups_fit_the_single_target_card(self):
        with patch.object(preview, '_mark') as mark:
            tk = self.dialog(DRAG, 'Apply + next')
        labels = [c.kwargs['text'] for c in tk.Label.call_args_list]
        self.assertIn('From  1919, 1079', labels)
        self.assertIn('To  0, 0', labels)
        arrows = tk.Canvas.return_value.create_line.call_args_list
        self.assertEqual(len(arrows), 2)
        for arrow in arrows:
            self.assertEqual(arrow.args, (959, 539, 0, 0))
            self.assertEqual(arrow.kwargs['arrow'], 'last')
        self.assertEqual([c.args[1:] for c in mark.call_args_list], [(959, 539), (0, 0), (129, 107), (1, 1)])
        self.assertEqual(mark.call_args_list[2].kwargs['accent'], preview.MINT)
        self.assertEqual(mark.call_args_list[3].kwargs['accent'], preview.GOLD)
        crops = tk.Canvas.call_args_list[1:]
        self.assertEqual([c.kwargs['height'] for c in crops], [108, 108])
        self.assertEqual(sum(c.kwargs['width'] for c in crops) + 8, 268)

    def test_read_only_close_and_actionable_explicit_apply(self):
        self.dialog({**CLICK, 'action': 'point'}, 'Close')
        self.dialog(dict(action='done', reason='Finished'), 'Close')
        self.dialog(CLICK, 'Apply + next')
        tk = self.dialog(TYPE, 'Apply')
        self.assertEqual([call.args[1] for call in tk.Text.return_value.insert.call_args_list],
                         [json.dumps(TYPE['value']), TYPE['reason']])
        tk.Text.return_value.configure.assert_called_with(state='disabled')

    def test_revision_requires_an_explicit_valid_submit_on_all_steps(self):
        for step in (CLICK, TYPE, {**CLICK, 'action': 'point'}, dict(action='done', reason='Finished')):
            self.dialog(step, 'Use goal', 'Change the goal')
        for goal in ('', ' ' * 4, 'x' * 321, 'first\nsecond'):
            self.dialog(CLICK, 'invalid', goal)

    def test_revision_cancel_or_close_never_sends_the_draft(self):
        for action in ('Stop', 'escape', 'dismiss', 'timeout'):
            self.dialog(CLICK, action, 'private draft')


if __name__ == '__main__':
    unittest.main()
