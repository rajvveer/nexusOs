"""Exercise the Windows launcher's controls on a withdrawn Tk root. No VM or clipboard access."""
import hashlib
from pathlib import Path
import sys
from threading import Event
import time
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
try:
    import nexus_fork_ui as ui
except ModuleNotFoundError as exc:
    if exc.name != 'tkinter':
        raise
    ui = None


@unittest.skipIf(ui is None, 'Tk not installed')
class LauncherTest(unittest.TestCase):
    def setUp(self):
        try:
            self.root = ui.tk.Tk()
        except ui.tk.TclError as exc:
            self.skipTest(str(exc))
        self.root.withdraw()
        self.addCleanup(self.root.destroy)
        self.errors = []
        self.root.report_callback_exception = lambda *exc: self.errors.append(exc)
        self.dialog = self.mock(ui, 'messagebox')
        self.files = self.mock(ui, 'filedialog')
        self.clipboard = self.mock(self.root, 'clipboard_append')
        self.mock(self.root, 'clipboard_clear')
        self.store = Mock()
        self.store.ghost_model = True
        self.demo = dict(name='Demo-1', title='Hello, NexusOS', chapter='12:40',
                         files=['README.md', 'hello.sh'], checkpoints=['start'],
                         size=1000000, pending=False, running=False)
        self.store.list.return_value = [self.demo]
        self.blob = ui.package.pack('Hello', '12:40', {'hello.sh': b'echo Hello\n'})
        self.digest = hashlib.sha256(self.blob).hexdigest()
        self.store.preview.return_value = self.blob
        self.store.inspect.return_value = dict(**self.demo, sha256=self.digest)
        self.store.export.return_value = self.digest
        self.store.link.return_value = ui.package.link(self.blob)

    def mock(self, obj, name):
        patcher = patch.object(obj, name)
        self.addCleanup(patcher.stop)
        return patcher.start()

    def open(self, initial=None):
        self.app = ui.Library(self.root, self.store, initial)
        self.wait()

    def wait(self):
        end = time.monotonic() + 5
        while self.app.busy and time.monotonic() < end:
            self.root.update()
            time.sleep(.01)
        self.root.update_idletasks()
        self.assertFalse(self.errors)
        self.assertFalse(self.app.busy)
        self.assertFalse(self.root.winfo_ismapped())

    def widgets(self, kind, parent=None):
        for widget in (parent or self.app.body).winfo_children():
            if isinstance(widget, kind):
                yield widget
            yield from self.widgets(kind, widget)

    def button(self, name):
        return next(b for b in self.widgets(ui.tk.Button, self.root) if b['text'] == name)

    def press(self, name):
        self.button(name).invoke()
        self.wait()

    def test_preview_then_explicit_import_only(self):
        source = Path('lesson.nxfork')
        with patch.object(ui.package, 'read', return_value=self.blob) as read:
            self.open(source)
            read.assert_called_once_with(source)
        code = next(self.widgets(ui.tk.Text))
        self.assertEqual(code.get('1.0', 'end-1c'), 'echo Hello\n')
        self.assertEqual(str(code['state']), 'disabled')
        self.store.import_package.assert_not_called()
        self.press('Import lesson')
        self.store.import_package.assert_called_once_with('Lesson-1', source, expected_sha256=self.digest)
        self.store.launch.assert_not_called()

    def test_share_selection_and_link_integrity(self):
        self.open()
        self.press('Share files')
        self.press('Review selection')
        self.files.asksaveasfilename.assert_not_called()
        next(self.widgets(ui.tk.Listbox)).selection_set(1)
        self.press('Review selection')
        self.store.preview.assert_called_once_with('Demo-1', ['hello.sh'], '12:40')
        self.store.export.assert_not_called()
        self.press('Cancel')
        self.assertEqual(next(self.widgets(ui.tk.Listbox)).curselection(), (1,))
        self.press('Review selection')
        self.files.asksaveasfilename.return_value = 'selected.nxfork'
        self.press('Save package')
        self.store.export.assert_called_once_with('Demo-1', Path('selected.nxfork'), ['hello.sh'], '12:40',
                                                  expected_sha256=self.digest)
        self.files.asksaveasfilename.return_value = 'ready.html'
        self.press('Save lesson page')
        self.store.card.assert_called_once_with(Path('selected.nxfork'), Path('ready.html'), expected_sha256=self.digest)
        self.clipboard.assert_not_called()
        self.store.inspect.return_value['sha256'] = 'b'*64
        self.press('Copy data link')
        self.dialog.showerror.assert_called_once()
        self.clipboard.assert_not_called()
        self.store.inspect.return_value['sha256'] = self.digest
        self.press('Copy data link')
        self.clipboard.assert_called_once_with(ui.package.link(self.blob))

    def test_course_order_and_explicit_confirmation(self):
        self.files.askopenfilenames.return_value = ['end.nxfork', 'start.nxfork']
        records = [
            dict(title='Loops', chapter='00:00', path=Path('start.nxfork'), files=['one.py'], sha256='1'*64),
            dict(title='Loops', chapter='12:40', path=Path('end.nxfork'), files=['two.py', 'end.md'], sha256='2'*64),
        ]
        self.store.course_preview.return_value = records
        self.app = ui.Library(self.root, self.store)
        self.root.geometry('900x610')
        self.wait()
        self.press('Build course')
        self.assertEqual((self.root.winfo_width(), self.root.winfo_height()), (900, 610))
        self.store.course_preview.assert_called_once_with([Path('end.nxfork'), Path('start.nxfork')])
        self.assertIn('Loops', [label['text'] for label in self.widgets(ui.tk.Label)])
        reader = next(self.widgets(ui.tk.Text))
        self.assertEqual(str(reader['state']), 'disabled')
        timeline = reader.get('1.0', 'end-1c')
        for name in ('start.nxfork', 'one.py', 'end.nxfork', 'two.py', 'end.md'):
            self.assertIn(name, timeline)
        self.assertLess(timeline.index('00:00'), timeline.index('12:40'))
        self.assertLess(timeline.index('one.py'), timeline.index('two.py'))
        self.dialog.askyesno.return_value = False
        self.press('Save course')
        self.files.asksaveasfilename.assert_not_called()
        self.dialog.askyesno.return_value = True
        self.files.asksaveasfilename.return_value = ''
        self.press('Save course')
        self.store.course.assert_not_called()
        self.files.asksaveasfilename.return_value = 'course.html'
        self.press('Save course')
        self.store.course.assert_called_once_with(records, Path('course.html'))
        self.assertEqual(next(self.widgets(ui.tk.Entry)).get(), 'course.html')
        self.store.launch.assert_not_called()
        self.store.import_package.assert_not_called()

    def test_course_cancel_and_validation(self):
        self.open()
        self.files.askopenfilenames.return_value = ()
        self.press('Build course')
        self.store.course_preview.assert_not_called()
        self.files.askopenfilenames.return_value = ('one.nxfork', 'two.nxfork')
        self.store.course_preview.side_effect = ValueError('Duplicate chapter')
        self.press('Build course')
        self.dialog.showerror.assert_called_once()
        self.store.course.assert_not_called()
        self.files.asksaveasfilename.assert_not_called()

    def test_checkpoint_fork_and_rollback(self):
        self.open()
        self.press('Save checkpoint')
        next(self.widgets(ui.tk.Entry)).insert(0, 'save1')
        self.press('Save')
        self.store.checkpoint.assert_called_once_with('Demo-1', 'save1')
        history = list(self.widgets(ui.tk.Listbox))[1]
        history.selection_set(0)
        self.dialog.askyesno.return_value = False
        self.press('Restore')
        self.store.rollback.assert_not_called()
        self.dialog.askyesno.return_value = True
        self.press('Restore')
        self.store.rollback.assert_called_once_with('Demo-1', 'start')
        list(self.widgets(ui.tk.Listbox))[1].selection_set(0)
        self.press('Fork here')
        self.press('Create copy')
        self.store.clone.assert_called_once_with('Demo-1', 'Demo-1-fork-1', 'start')

    def test_busy_blocks_actions_and_close(self):
        wait = Event()
        self.store.launch.side_effect = lambda name: wait.wait(3)
        self.open()
        try:
            self.button('Launch desktop').invoke()
            self.assertTrue(self.app.busy)
            self.button('Demo').invoke()
            self.assertEqual(self.button('Ghost settings')['state'], 'disabled')
            self.store.demo.assert_not_called()
            self.app.close()
            self.dialog.showinfo.assert_called_once()
        finally:
            wait.set()
            self.wait()
        self.store.launch.assert_called_once_with('Demo-1')

    def test_ghost_setup_test_is_explicit_and_never_shows_secrets(self):
        import nexus_ghost_api as api
        secret = 'sk-test-not-a-real-credential'
        self.app = ui.Library(self.root, self.store)
        self.root.geometry('900x610')
        self.wait()
        self.press('Ghost settings')
        self.press('API key')
        self.assertLessEqual(self.app.body.winfo_reqheight(), self.app.body.winfo_height())
        self.assertLessEqual(self.app.body.winfo_reqwidth(), self.app.body.winfo_width())
        provider = next(self.widgets(ui.ttk.Combobox))
        model, key = [v for v in self.widgets(ui.tk.Entry) if v is not provider]
        self.assertEqual(model.get(), api.PROVIDERS[provider.get()])
        self.assertTrue(key['show'])
        self.assertFalse(int(key['exportselection']))
        self.press('Use API model')
        self.assertIs(self.store.ghost_model, True)
        key.insert(0, secret)
        provider.set('OpenRouter')
        provider.event_generate('<<ComboboxSelected>>')
        self.wait()
        self.assertEqual(key.get(), '')
        self.assertEqual(model.get(), api.PROVIDERS['OpenRouter'])
        model.delete(0, 'end')
        model.insert(0, 'provider/test-model')
        key.insert(0, secret)
        with patch.object(api.ApiModel, 'answer', side_effect=[RuntimeError(secret), secret]) as send:
            send.assert_not_called()
            self.press('Test connection')
            self.assertIn('failed', self.app.status['text'])
            self.dialog.showerror.assert_not_called()
            self.assertNotIn(secret, self.app.status['text'])
            self.assertIs(self.store.ghost_model, True)
            self.assertTrue(provider.instate(['readonly', '!disabled']))
            self.press('Test connection')
            self.assertIn('Connected', self.app.status['text'])
            self.assertNotIn(secret, self.app.status['text'])
            self.press('Use API model')
            self.assertEqual(send.call_count, 2)
            send.assert_called_with('Reply with OK.')
        self.assertEqual(self.store.ghost_model.provider, 'OpenRouter')
        self.assertEqual(self.store.ghost_model.model, 'provider/test-model')
        self.assertIn('OpenRouter', self.app.ghost_status['text'])
        self.press('Ghost settings')
        self.assertEqual(next(e for e in self.widgets(ui.tk.Entry) if e['show']).get(), '')
        provider = next(self.widgets(ui.ttk.Combobox))
        provider.set('Gemini')
        provider.event_generate('<<ComboboxSelected>>')
        self.wait()
        with patch.object(api.ApiModel, 'answer') as send:
            self.press('Test connection')
            send.assert_not_called()
        self.assertEqual(self.store.ghost_model.provider, 'OpenRouter')
        self.press('Clear key')
        self.assertIs(self.store.ghost_model, False)
        self.clipboard.assert_not_called()
        self.store.launch.assert_not_called()

    def test_live_is_explicit_and_requires_ghost(self):
        self.demo['ghost'] = True
        self.open()
        self.store.launch.assert_not_called()
        self.press('Ghost Live')
        self.store.launch.assert_called_once_with('Demo-1', live=True)
        self.store.ghost_model = False
        self.app.refresh()
        self.wait()
        with self.assertRaises(StopIteration):
            self.button('Ghost Live')

    def test_groq_launcher_opens_ready_but_never_auto_sends(self):
        import nexus_ghost_api as api
        with patch.object(api.ApiModel, 'answer') as send:
            self.app = ui.Library(self.root, self.store, groq=True)
            self.root.geometry('900x610')
            self.wait()
            provider = next(self.widgets(ui.ttk.Combobox))
            self.assertEqual(provider.get(), 'Groq')
            fields = [v for v in self.widgets(ui.tk.Entry) if v is not provider]
            self.assertEqual(fields[0].get(), 'openai/gpt-oss-120b')
            self.assertEqual(fields[1].get(), '')
            self.assertTrue(fields[1]['show'])
            self.assertLessEqual(self.app.body.winfo_reqheight(), self.app.body.winfo_height())
            send.assert_not_called()
            self.store.launch.assert_not_called()

    def test_ghost_modes_apply_to_next_launch_only(self):
        self.demo['ghost'] = False
        self.open()
        self.assertTrue(any('predates Ghost' in w['text'] for w in self.widgets(ui.tk.Label)))
        self.press('Ghost settings')
        self.press('Off')
        self.press('Cancel')
        self.assertIs(self.store.ghost_model, True)
        self.press('Ghost settings')
        self.press('Off')
        self.press('Turn off AI')
        self.assertIs(self.store.ghost_model, False)
        self.press('Ghost settings')
        self.press('Local')
        self.press('Use local model')
        self.assertIs(self.store.ghost_model, True)
        self.store.launch.assert_not_called()

    def test_paste_rejects_paths(self):
        self.open()
        self.press('Paste data link')
        data = next(self.widgets(ui.tk.Text))
        data.insert('1.0', 'file.nxfork')
        self.press('Preview lesson')
        self.dialog.showerror.assert_not_called()
        data.delete('1.0', 'end')
        data.insert('1.0', ui.package.link(self.blob))
        self.press('Preview lesson')
        self.button('Import lesson')
        self.press('Cancel')
        self.store.import_package.assert_not_called()

    def test_new_lesson_and_demo(self):
        self.store.list.return_value = []
        self.open()
        self.press('Create demo desktop')
        self.store.demo.assert_called_once_with('Demo-1')
        self.files.askopenfilenames.return_value = ['one.txt', 'two.md']
        self.press('+   New project')
        self.press('Create desktop')
        self.store.create.assert_called_once_with('Project-1', 'one', '00:00', [Path('one.txt'), Path('two.md')])
        self.store.launch.assert_not_called()


if __name__ == '__main__':
    unittest.main()
