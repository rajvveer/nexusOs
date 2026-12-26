"""Nexus Fork desktop library. Launch with nexus_fork.py gui."""
import hashlib
from pathlib import Path
from queue import Empty, Queue
from threading import Thread
from time import monotonic
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

import nexus_fork_package as package


BG, NAV, CARD, INPUT = '#11161f', '#191f2b', '#202a39', '#0d121b'
TEXT, MUTED, ACCENT, WARM = '#f0f4fa', '#a6b7cd', '#6ae5cb', '#ffc286'
BUTTON, OVER, ACTIVE = '#303e53', '#40516b', '#94f7e0'
FONT, MONO = 'Segoe UI', 'Consolas'
NAME_HINT = 'Use up to 48 letters, digits, hyphens or underscores. Start with a letter or digit.'
PACKAGES = [('Nexus Fork package', '*.nxfork')]


def frame(parent, color=None, **kw):
    return tk.Frame(parent, bg=color or parent['bg'], **kw)


def text(parent, value, size=15, color=TEXT, bold=False, **kw):
    return tk.Label(parent, text=value, fg=color, bg=parent['bg'], anchor='w', justify='left',
                    font=(FONT, -size, 'bold' if bold else 'normal'), bd=0, padx=0, pady=0, **kw)


def button(parent, value, action, primary=False):
    normal, hover = (ACCENT, ACTIVE) if primary else (BUTTON, OVER)
    ink = BG if primary else TEXT
    b = tk.Button(parent, text=value, command=action, font=(FONT, -14, 'bold'), relief='flat', bd=0,
                  padx=14, pady=8, cursor='hand2', bg=normal, activebackground=hover, fg=ink,
                  activeforeground=ink, disabledforeground='#7f8b9b')
    b.bind('<Enter>', lambda _: b.configure(bg=hover))
    b.bind('<Leave>', lambda _: b.configure(bg=normal))
    b.bind('<Return>', lambda _: b.invoke())
    return b


def field(parent, label, default='', readonly=False):
    text(parent, label, 14, MUTED, True).pack(fill='x', pady=(12, 5))
    entry = tk.Entry(parent, bg=INPUT, readonlybackground=INPUT, insertbackground=TEXT, fg=TEXT,
                     font=(MONO, -15), bd=0, highlightthickness=1, highlightcolor=ACCENT,
                     highlightbackground=BUTTON)
    entry.pack(fill='x', ipady=8)
    entry.insert(0, default)
    if readonly:
        entry.configure(state='readonly')
    return entry


def choices(parent, values, multiple=False, rows=4):
    box = frame(parent, INPUT)
    box.pack(fill='both', expand=True, pady=(8, 0))
    items = tk.Listbox(box, bg=INPUT, fg=TEXT, font=(MONO, -16), activestyle='underline', width=1,
                       highlightthickness=1, highlightbackground=INPUT, highlightcolor=ACCENT,
                       selectmode='multiple' if multiple else 'browse', height=rows, bd=4, relief='flat',
                       selectbackground='#225956', selectforeground='#aefff0', exportselection=False)
    def track(axis, view):
        vertical = axis == 'y'
        scroll = ttk.Scrollbar(box, orient='vertical' if vertical else 'horizontal', command=view)

        def update(start, end):
            scroll.set(start, end)
            if float(start) <= 0 and float(end) >= 1:
                scroll.grid_remove()
            else:
                scroll.grid(row=0 if vertical else 1, column=1 if vertical else 0, sticky='nsew')
        items.configure(**{axis + 'scrollcommand': update})

    track('x', items.xview)
    track('y', items.yview)
    box.grid_columnconfigure(0, weight=1)
    box.grid_rowconfigure(0, weight=1)
    items.insert('end', *values)
    items.grid(row=0, column=0, sticky='nsew')
    return items


class Library:
    def __init__(self, root, store, initial=None, *, groq=False):
        self.root, self.store = root, store
        self.records, self.selected, self.busy = {}, None, False
        root.configure(bg=BG)
        root.title('Nexus Ghost   /   Groq' if groq else 'Nexus Fork   /   NexusOS')
        width = max(900, min(1040, root.winfo_screenwidth() - 48))
        height = max(610, min(686, root.winfo_screenheight() - 100))
        root.geometry(f'{width}x{height}')
        root.minsize(900, 610)
        root.protocol('WM_DELETE_WINDOW', self.close)

        nav = frame(root, NAV, padx=19, pady=22, width=238)
        nav.pack(side='left', fill='y')
        nav.pack_propagate(False)
        brand = frame(nav)
        brand.pack(fill='x', pady=(0, 28))
        mark = tk.Canvas(brand, bg=NAV, width=36, height=36, highlightthickness=0)
        mark.pack(side='left', padx=(0, 8))
        mark.create_line(9, 28, 9, 8, fill=ACCENT, width=3)
        mark.create_line(9, 22, 25, 16, 25, 8, fill=ACCENT, width=3)
        for x, y in ((9, 28), (9, 8), (25, 8)):
            mark.create_oval(x-4, y-4, x+4, y+4, fill=NAV, outline=ACCENT, width=2)
        text(brand, 'Nexus Fork', 23, TEXT, True).pack(side='left')
        button(nav, '+   New project', self.create, True).pack(fill='x')
        button(nav, 'Import package', self.open_file).pack(fill='x', pady=8)
        button(nav, 'Paste data link', self.paste).pack(fill='x')
        button(nav, 'Build course', self.course).pack(fill='x', pady=(8, 0))
        button(nav, 'Ghost settings', self.ghost_settings).pack(fill='x', pady=(8, 0))
        self.ghost_status = text(nav, self.ghost_label(), 13, ACCENT, True)
        self.ghost_status.pack(fill='x', pady=(5, 0))
        text(nav, 'MY DESKTOPS', 12, MUTED, True).pack(fill='x', pady=(18, 0))
        bottom = frame(nav)
        bottom.pack(side='bottom', fill='x', pady=(14, 0))
        button(bottom, 'Demo', self.demo).pack(side='left')
        button(bottom, 'Refresh', self.refresh).pack(side='right')
        self.names = choices(nav, [])
        self.names.bind('<<ListboxSelect>>', self.pick)
        self.status = text(root, '', 14, MUTED)
        self.status.pack(side='bottom', fill='x', padx=32, pady=(0, 20))
        self.body = frame(root, padx=32, pady=25)
        self.body.pack(fill='both', expand=True)
        root.bind('<Escape>', lambda _: self.home() if not self.busy else None)
        after = (lambda: self.ghost_settings('API key')) if groq else None
        self.refresh(after=(lambda: self.inspect(initial)) if initial else after)

    def close(self):
        if self.busy:
            messagebox.showinfo('Still working', 'Shut down any open NexusOS desktop and wait for the current task to finish.',
                                parent=self.root)
        else:
            self.store.ghost_model = False
            self.root.destroy()

    def notice(self, value, color=MUTED):
        self.status.configure(text=value, fg=color)

    def work(self, label, task, done):
        """Only the main thread may touch Tk, including reads from input fields."""
        if self.busy:
            return
        self.busy = True
        self.notice(label, ACCENT)
        result = Queue()
        disabled = []

        def freeze(parent):
            for widget in parent.winfo_children():
                if isinstance(widget, (tk.Button, tk.Entry, tk.Text, tk.Listbox)) and widget['state'] in ('normal', 'active'):
                    widget.configure(state='disabled')
                    disabled.append(widget)
                elif isinstance(widget, ttk.Combobox) and widget.instate(['!disabled']):
                    widget.state(['disabled'])
                    disabled.append(widget)
                freeze(widget)
        freeze(self.root)

        def worker():
            try:
                result.put((True, task()))
            except Exception as exc:
                result.put((False, str(exc) or type(exc).__name__))

        def poll():
            try:
                success, value = result.get_nowait()
            except Empty:
                self.root.after(60, poll)
                return
            for widget in disabled:
                if isinstance(widget, ttk.Combobox):
                    widget.state(['!disabled'])
                else:
                    widget.configure(state='normal')
            self.busy = False
            if success:
                self.notice('Ready')
                done(value)
            else:
                self.notice('Could not finish. Check the details and try again.', WARM)
                messagebox.showerror('Nexus Fork', value[:900], parent=self.root)

        Thread(target=worker, daemon=False).start()
        self.root.after(60, poll)

    def refresh(self, name=None, note='Saved on this PC', after=None):
        def loaded(records):
            self.records = {r['name']: r for r in records}
            self.names.delete(0, 'end')
            self.names.insert('end', *self.records)
            self.selected = name or self.selected
            if self.selected not in self.records:
                self.selected = next(iter(self.records), None)
            self.home()
            self.notice(note)
            if after:
                after()
        self.work('Reading local desktops…', self.store.list, loaded)

    def pick(self, _event):
        if not self.busy and self.names.curselection():
            self.selected = self.names.get(self.names.curselection()[0])
            self.home()

    def page(self, heading, sub, back=True):
        for child in self.body.winfo_children():
            child.destroy()
        self.notice('Local library')
        row = frame(self.body)
        row.pack(fill='x', pady=(0, 6))
        if back:
            button(row, 'Cancel', back if callable(back) else self.home).pack(side='right')
        text(row, heading, 25 if len(heading) < 45 else 19, TEXT, True, wraplength=550).pack(side='left')
        text(self.body, sub, 15, MUTED, wraplength=570).pack(fill='x', pady=(0, 9))

    def home(self):
        if self.selected is None:
            self.page('Start at the interesting part',
                      'Open a lesson in your own NexusOS desktop. Save a checkpoint, experiment and return to it anytime.', False)
            hero = frame(self.body, CARD, padx=26, pady=24)
            hero.pack(fill='x', pady=18)
            text(hero, 'SAMPLE LESSON      /      12:40', 13, ACCENT, True).pack(fill='x')
            text(hero, 'Hello, NexusOS', 28, TEXT, True).pack(fill='x', pady=(12, 6))
            text(hero, 'Edit a Python or shell script and try it in Terminal. The demo gives you a private copy of the lesson files.',
                 16, TEXT, wraplength=500).pack(fill='x')
            button(hero, 'Create demo desktop', self.demo, True).pack(anchor='w', pady=(22, 0))
            text(self.body, 'Teaching a class?', 17, TEXT, True).pack(fill='x')
            text(self.body, 'Choose New project to bring your own text files. Share a package or copy a data link for a small lesson.',
                 15, MUTED, wraplength=550).pack(fill='x', pady=6)
            return
        name = self.selected
        i = list(self.records).index(name)
        self.names.selection_clear(0, 'end')
        self.names.selection_set(i)
        self.names.activate(i)
        self.names.see(i)
        item = self.records[name]
        self.page(item['title'], '   /   '.join(filter(None, [name, item['chapter'], f"{item['size'] / 2**20:.1f} MiB"])), False)
        if item['running']:
            text(self.body, 'This desktop is in use. Shut it down and click Refresh.', 15, WARM).pack(anchor='w')
            return
        if item.get('ghost') is False:
            text(self.body, 'This desktop predates Ghost. Choose Demo to try it on a new desktop.',
                 14, WARM, wraplength=555).pack(fill='x', pady=(0, 8))
        if item['pending']:
            text(self.body, 'Last shutdown unconfirmed. Check your recovery points before continuing.',
                 14, WARM, wraplength=555).pack(fill='x', pady=(0, 8))
        bar = frame(self.body)
        bar.pack(fill='x', pady=(6, 20))
        button(bar, 'Launch desktop', lambda: self.change(
            'Desktop session active. Shut down inside NexusOS to return.', lambda: self.store.launch(name),
            name, 'Desktop session ended'), True).pack(side='left')
        if item.get('ghost') is True and self.store.ghost_model:
            button(bar, 'Ghost Live', lambda: self.change(
                'Focus NexusOS to see Ghost Live. Shut down inside NexusOS to return.', lambda: self.store.launch(name, live=True),
                name, 'Desktop session ended')).pack(side='left', padx=(9, 0))
        button(bar, 'Fork a copy', self.clone).pack(side='left', padx=9)
        button(bar, 'Share files', self.share).pack(side='left')
        columns = frame(self.body)
        columns.pack(fill='both', expand=True)
        columns.grid_columnconfigure((0, 1), weight=1, uniform='card')
        columns.grid_rowconfigure(0, weight=1)
        left, right = (frame(columns, CARD, padx=16, pady=15) for _ in range(2))
        left.grid(row=0, column=0, sticky='nsew', padx=(0, 7))
        right.grid(row=0, column=1, sticky='nsew', padx=(7, 0))
        text(left, 'Project files', 18, TEXT, True).pack(fill='x')
        text(left, '/home/nexus/Project', 14, ACCENT).pack(fill='x', pady=(5, 2))
        choices(left, item['files'])
        text(left, 'Original filenames eligible for sharing', 13, MUTED, wraplength=230).pack(fill='x', pady=(9, 0))
        text(right, 'Checkpoints', 18, TEXT, True).pack(fill='x')
        points = item['checkpoints']
        text(right, 'Select a point below' if points else 'Save your first return point', 14, MUTED).pack(fill='x', pady=(5, 2))
        history = choices(right, points, rows=2)
        button(right, 'Save checkpoint', self.checkpoint).pack(fill='x', pady=(10, 0))
        if points:
            def choose(action):
                if history.curselection():
                    action(history.get(history.curselection()[0]))
                else:
                    self.notice('Select a checkpoint first.', WARM)
            actions = frame(right)
            actions.pack(fill='x', pady=(7, 0))
            button(actions, 'Restore', lambda: choose(self.rollback)).pack(side='left')
            button(actions, 'Fork here', lambda: choose(self.clone)).pack(side='right')

    def change(self, label, task, name, note):
        self.work(label, task, lambda _: self.refresh(name, note))

    def ghost_label(self):
        active = self.store.ghost_model
        mode = 'Local' if active is True else 'Off' if active is False else active.provider
        return f'Ghost   /   {mode}'

    def ghost_settings(self, mode=None):
        from nexus_ghost_api import ApiModel, PROVIDERS
        active = self.store.ghost_model
        current = 'Local' if active is True else 'Off' if active is False else 'API key'
        mode = mode or current
        self.page('Nexus Ghost', 'Choose Ghost Live for a floating bar or Launch desktop and press Ctrl+Shift+Space for the in-app assistant.')
        tabs = frame(self.body)
        tabs.pack(fill='x', pady=(4, 12))
        for name in ('Local', 'API key', 'Off'):
            button(tabs, name, lambda value=name: self.ghost_settings(value) if value != mode else None,
                   name == mode).pack(side='left', padx=(0, 8))
        card = frame(self.body, CARD, padx=18, pady=14)
        card.pack(fill='x')

        def apply(value):
            self.store.ghost_model = value
            label = self.ghost_label()
            self.ghost_status.configure(text=label)
            self.home()
            self.notice(label + '   ·   Ready for the next desktop launch.', ACCENT)

        if mode != 'API key':
            local = mode == 'Local'
            text(card, 'Run on this PC' if local else 'Disconnect the model', 18, TEXT, True).pack(fill='x')
            details = ('Ghost uses Ollama on Windows. Chat needs llama3.2:3b and Ask screen needs '
                       'llama3.2-vision:11b or Windows offline text recognition. In Ghost Live, Run lets Ghost see up to five guest frames.'
                       if local else 'Keep desktop shortcuts like Open Notes. Chat, screen questions and voice input will be unavailable.')
            text(card, details, 15, MUTED, wraplength=505).pack(fill='x', pady=(6, 0))
            if current == 'API key':
                text(card, 'Applying this change clears the current API key.', 14, WARM).pack(fill='x', pady=(10, 0))
            button(self.body, 'Use local model' if local else 'Turn off AI', lambda: apply(local), True).pack(anchor='w', pady=14)
            return

        row = frame(card)
        row.pack(fill='x')
        left = frame(row)
        left.pack(side='left', fill='y', padx=(0, 12))
        text(left, 'Provider', 14, MUTED, True).pack(fill='x', pady=(12, 5))
        provider = ttk.Combobox(left, values=tuple(PROVIDERS), state='readonly', width=14,
                                font=(FONT, -15), exportselection=False)
        provider.pack(fill='x', ipady=6)
        provider.set(active.provider if current == 'API key' else next(iter(PROVIDERS)))
        right = frame(row)
        right.pack(side='left', fill='x', expand=True)
        model = field(right, 'Model ID', active.model if current == 'API key' else PROVIDERS[provider.get()])
        key = field(card, 'API key   ·   Kept in memory until you close the launcher')
        key.configure(show='●', exportselection=False)
        for event in ('<<Copy>>', '<<Cut>>'):
            key.bind(event, lambda _: 'break')
        text(card, 'Ghost Live can send your request and up to 5 guest frames per task. API charges may apply. Right-click the bar and select the shield to check the model.',
             14, MUTED, wraplength=510).pack(fill='x', pady=(12, 0))
        detail = text(card, '', 14, ACCENT, wraplength=510)
        detail.pack(fill='x', pady=(4, 0))

        def update_models(_=None):
            from nexus_ghost_api import GROQ_OSS
            pair = provider.get() == 'Groq' and model.get().strip() in GROQ_OSS
            detail.configure(text=('Groq uses GPT-OSS for chat and Qwen 3.8 27B for screens.' if pair else
                                   'Choose a model with image input for screen questions.'))
        model.bind('<KeyRelease>', update_models)
        update_models()
        text(card, 'Test connection asks for an OK reply without sharing your files.',
             14, WARM, wraplength=510).pack(fill='x', pady=(6, 0))

        def changed(_):
            # Never carry a pasted key from one provider to another.
            key.delete(0, 'end')
            model.delete(0, 'end')
            model.insert(0, PROVIDERS[provider.get()])
            update_models()
            self.notice('Enter the key for ' + provider.get() + '.')
        provider.bind('<<ComboboxSelected>>', changed)

        def submit(test=False):
            name, ident, secret = provider.get(), model.get().strip(), key.get().strip()
            if not secret and current == 'API key' and (name, ident) == (active.provider, active.model):
                candidate = active
            elif not secret or not ident:
                self.notice('Enter a model ID and its API key.', WARM)
                return
            else:
                try:
                    candidate = ApiModel(name, ident, secret)
                except (ValueError, RuntimeError):
                    self.notice('Check the provider, model ID and key format.', WARM)
                    return
            if not test:
                apply(candidate)
                return

            def check():
                # Keep test traffic separate from conversations. Do not display
                # provider responses or errors that could contain the key.
                try:
                    candidate.reset()
                    started = monotonic()
                    if candidate.answer('Reply with OK.'):
                        return monotonic() - started
                except Exception:
                    return None
                finally:
                    candidate.reset()
            self.work('Testing ' + name + '…', check, lambda seconds: self.notice(
                f'Connected to {name}. Test reply in {seconds:.2f} s.' if seconds is not None else
                'Connection failed. Check the key, model, quota and network.', ACCENT if seconds is not None else WARM))

        def clear():
            key.delete(0, 'end')
            if current == 'API key':
                apply(False)
                self.notice('API key cleared. Ghost is off.', ACCENT)
            else:
                self.notice('Key field cleared.')

        actions = frame(self.body)
        actions.pack(fill='x', pady=(14, 0))
        button(actions, 'Use API model', submit, True).pack(side='left')
        button(actions, 'Test connection', lambda: submit(True)).pack(side='left', padx=8)
        button(actions, 'Clear key', clear).pack(side='right')
        key.focus_set()
        if current == 'API key':
            self.notice('Leave the key blank to keep the current connection. Clear key turns off AI.')

    def suggest(self, stem):
        used = {s.casefold() for s in self.records}
        stem = stem[:40]
        i = 1
        while (candidate := f'{stem}-{i}').casefold() in used:
            i += 1
        return candidate

    def demo(self):
        name = self.suggest('Demo')
        self.change('Creating a private demo…', lambda: self.store.demo(name), name, 'Demo ready. Launch it to begin.')

    def create(self):
        paths = filedialog.askopenfilenames(title='Choose up to 24 text files', parent=self.root)
        if not paths:
            return
        self.page('New project', 'Up to 24 text files, 256 KiB each and 1 MiB total. Use unique ASCII filenames up to 48 characters without spaces.')
        name = field(self.body, 'Desktop name', self.suggest('Project'))
        title = field(self.body, 'Lesson title', Path(paths[0]).stem[:80])
        chapter = field(self.body, 'Chapter or timestamp', '00:00')
        choices(self.body, [Path(p).name for p in paths], rows=2)

        def submit():
            n, t, c = (v.get().strip() for v in (name, title, chapter))
            self.change('Building project…', lambda: self.store.create(n, t, c, [Path(p) for p in paths]),
                        n, 'Project ready. Launch it to open your desktop.')
        button(self.body, 'Create desktop', submit, True).pack(anchor='w', pady=(14, 0))

    def clone(self, checkpoint=None):
        old = self.selected
        self.page('Fork a copy', 'The new desktop starts from ' + (checkpoint or 'your current disk') +
                  '. All local files and accounts come with it. Keep this copy private.')
        name = field(self.body, 'New desktop name', self.suggest(old[:32] + '-fork'))
        text(self.body, NAME_HINT, 14, MUTED, wraplength=525).pack(fill='x', pady=10)

        def submit():
            new = name.get().strip()
            self.change('Forking desktop…', lambda: self.store.clone(old, new, checkpoint), new, 'Your copy is ready.')
        button(self.body, 'Create copy', submit, True).pack(anchor='w', pady=12)

    def checkpoint(self):
        name = self.selected
        self.page('Save checkpoint', 'A checkpoint keeps a private copy of your desktop disk. You can restore it or fork a new desktop from it.')
        label = field(self.body, 'Checkpoint name')
        text(self.body, NAME_HINT, 14, MUTED, wraplength=525).pack(fill='x', pady=10)

        def submit():
            point = label.get().strip()
            self.change('Saving checkpoint…', lambda: self.store.checkpoint(name, point), name, 'Checkpoint saved.')
        button(self.body, 'Save', submit, True).pack(anchor='w', pady=12)
        label.focus_set()

    def rollback(self, point):
        name = self.selected
        if messagebox.askyesno('Restore checkpoint', f'Restore {name} to {point}?\n\nYour current disk will be saved as a separate recovery point first.',
                               parent=self.root, default='no'):
            self.change('Restoring desktop…', lambda: self.store.rollback(name, point), name, 'Checkpoint restored.')

    def course(self):
        paths = filedialog.askopenfilenames(parent=self.root, filetypes=PACKAGES,
                                            title='Choose 2–12 reviewed packages with one title and distinct chapters (2 MiB total)')
        if paths:
            self.work('Checking chapter packages…', lambda: self.store.course_preview([Path(p) for p in paths]),
                      self.review_course)

    def review_course(self, records):
        self.page('Review course', 'Check the order of your chapters. The standalone HTML page includes a timeline and a download for each package.')
        text(self.body, records[0]['title'], 18, TEXT, True, wraplength=565).pack(fill='x', pady=(4, 8))
        pane = frame(self.body)
        pane.pack(fill='both', expand=True)
        timeline = tk.Text(pane, bg=INPUT, fg=TEXT, font=(MONO, -14), height=5, width=1, wrap='word',
                           padx=15, pady=8, bd=0)
        scroll = ttk.Scrollbar(pane, orient='vertical', command=timeline.yview)
        scroll.pack(side='right', fill='y')
        timeline.configure(yscrollcommand=scroll.set)
        timeline.pack(fill='both', expand=True)
        timeline.tag_configure('chapter', foreground=ACCENT, font=(FONT, -16, 'bold'), spacing1=7)
        timeline.tag_configure('package', foreground=MUTED, font=(FONT, -14))
        timeline.tag_configure('files', spacing1=4, spacing3=7)
        for record in records:
            timeline.insert('end', record['chapter'], 'chapter')
            timeline.insert('end', '     ' + record['path'].name + '\n', 'package')
            timeline.insert('end', '   ·   '.join(record['files']) + '\n', 'files')
        timeline.configure(state='disabled')
        text(self.body, 'Anyone with the page can read and download every listed file.', 14, WARM,
             wraplength=555).pack(fill='x', pady=12)

        def saved(path):
            self.page('Course saved', 'Open the HTML file in a browser to try the timeline and download the chapters. Nothing was uploaded.', False)
            field(self.body, 'Course page on this PC', str(path), readonly=True)
            button(self.body, 'Done', self.home, True).pack(anchor='w', pady=16)

        def save():
            count = sum(len(record['files']) for record in records)
            if not messagebox.askyesno('Save course', f'Include all {count} files from {len(records)} chapters in one page?\n\n'
                                       'Anyone who receives the page can download them.', parent=self.root, default='no'):
                return
            dest = filedialog.asksaveasfilename(parent=self.root, title='Save a standalone course page',
                                                filetypes=[('HTML page', '*.html')], defaultextension='.html',
                                                initialdir=str(records[0]['path'].parent), initialfile='course.html')
            if dest:
                self.work('Verifying chapters and saving course…', lambda: self.store.course(records, Path(dest)),
                          lambda _: saved(dest))
        button(self.body, 'Save course', save, True).pack(side='left', anchor='n')
        button(self.body, 'Choose again', self.course).pack(side='left', anchor='n', padx=10)

    def open_file(self):
        path = filedialog.askopenfilename(parent=self.root, filetypes=PACKAGES, title='Preview a Nexus Fork package')
        if path:
            self.inspect(Path(path))

    def paste(self):
        self.page('Paste a data link', 'A nexusfork: link contains the lesson files. You can read the files before importing.')
        data = tk.Text(self.body, width=1, height=8, bg=INPUT, fg=TEXT, insertbackground=TEXT, padx=12, pady=12,
                       font=(MONO, -15), wrap='char', bd=0)
        data.pack(fill='x', pady=12)
        data.focus_set()

        def submit():
            source = data.get('1.0', 'end-1c').strip()
            if not source.startswith('nexusfork:') or len(source) > package.MAX_LINK:
                self.notice(f'Use a nexusfork: link up to {package.MAX_LINK} characters.', WARM)
                return
            self.inspect(source)
        button(self.body, 'Preview lesson', submit, True).pack(anchor='w')

    def inspect(self, source):
        self.work('Checking package…', lambda: package.read(source), lambda blob: self.preview(blob, source))

    def preview(self, blob, source=None, selected=()):
        title, chapter, files = package.unpack(blob)
        digest = hashlib.sha256(blob).hexdigest()
        importing = source is not None
        if importing:
            self.page('Review lesson', 'Read the files before importing. A checksum can detect changes but cannot verify the author.')
        else:
            self.page('Review before sharing', 'Check the title, chapter and every selected file for private data. Anyone with a copy can read them.',
                      back=lambda: self.share(selected, chapter))
        text(self.body, title, 16, TEXT, True, wraplength=565).pack(fill='x')
        if chapter:
            text(self.body, chapter, 14, ACCENT, wraplength=565).pack(fill='x')
        field(self.body, 'SHA-256', digest, readonly=True)
        reader = frame(self.body)
        reader.pack(fill='both', expand=True, pady=(9, 0))
        sidebar = frame(reader, width=177)
        sidebar.pack(side='left', fill='y', padx=(0, 10))
        sidebar.pack_propagate(False)
        text(sidebar, f'Files  ·  {len(files)}', 14, MUTED, True).pack(fill='x')
        names = choices(sidebar, list(files), rows=2)
        page = text(reader, '', 14, MUTED, wraplength=392)
        page.pack(fill='x')
        pane = frame(reader)
        pane.pack(fill='both', expand=True, pady=(8, 0))
        code = tk.Text(pane, bg=INPUT, fg=TEXT, font=(MONO, -14), height=3, width=1, wrap='char',
                       padx=8, pady=6, bd=0, state='disabled')
        scroll = ttk.Scrollbar(pane, orient='vertical', command=code.yview)
        scroll.pack(side='right', fill='y')
        code.configure(yscrollcommand=scroll.set)
        code.pack(fill='both', expand=True)

        def show(_event=None):
            if not names.curselection():
                return
            file = names.get(names.curselection()[0])
            page.configure(text=f'{file}   ·   {len(files[file]):,} bytes')
            data = files[file].decode('utf-8-sig').replace('\r\n', '\n').replace('\r', '\n')
            code.configure(state='normal')
            code.delete('1.0', 'end')
            code.insert('1.0', data)
            code.yview_moveto(0)
            code.configure(state='disabled')
        names.bind('<<ListboxSelect>>', show)
        names.selection_set(0)
        show()

        if importing:
            name = field(self.body, 'Name for your private desktop', self.suggest('Lesson'))

            def submit():
                n = name.get().strip()
                self.change('Importing into a new desktop…',
                            lambda: self.store.import_package(n, source, expected_sha256=digest),
                            n, 'Import complete. Review scripts before running them.')
            button(self.body, 'Import lesson', submit, True).pack(anchor='w', pady=(12, 0))
        else:
            name = self.selected

            def save():
                path = filedialog.asksaveasfilename(parent=self.root, title='Save a new package', filetypes=PACKAGES,
                                                    defaultextension='.nxfork', initialfile=name + '.nxfork')
                if path:
                    dest = Path(path)
                    self.work('Saving reviewed files…',
                              lambda: self.store.export(name, dest, selected, chapter, expected_sha256=digest),
                              lambda sha: self.saved(dest, sha))
            button(self.body, 'Save package', save, True).pack(anchor='w', pady=(12, 0))

    def share(self, previous=(), at=None):
        name = self.selected
        item = self.records[name]
        self.page('Share project files', 'Click each file you want to include. Review the current contents before saving your lesson.')
        chapter = field(self.body, 'Chapter or timestamp', item['chapter'] if at is None else at)
        files = choices(self.body, item['files'], multiple=True)
        for i, filename in enumerate(item['files']):
            if filename in previous:
                files.selection_set(i)
        text(self.body, 'Only the selected files, lesson title and chapter travel with the package.',
             14, MUTED, wraplength=550).pack(fill='x', pady=10)

        def submit():
            chosen = [files.get(i) for i in files.curselection()]
            if not chosen:
                self.notice('Choose at least one project file.', WARM)
                return
            c = chapter.get().strip()
            self.work('Reading selected files…', lambda: self.store.preview(name, chosen, c),
                      lambda blob: self.preview(blob, selected=chosen))
        button(self.body, 'Review selection', submit, True).pack(anchor='w')

    def saved(self, path, digest):
        self.page('Package saved', 'Send the .nxfork file directly or save a standalone HTML lesson page with a preview and download. Small lessons also fit into a data link.', False)
        field(self.body, 'File on this PC', str(path), readonly=True)
        field(self.body, 'SHA-256', digest, readonly=True)
        text(self.body, 'The page and link each contain the files. Anyone with a copy can read them.',
             14, WARM, wraplength=550).pack(fill='x', pady=18)

        def card():
            dest = filedialog.asksaveasfilename(parent=self.root, title='Save a standalone lesson page',
                                                filetypes=[('HTML page', '*.html')], defaultextension='.html',
                                                initialdir=str(path.parent), initialfile=path.with_suffix('.html').name)
            if dest:
                self.work('Saving lesson page…', lambda: self.store.card(path, Path(dest), expected_sha256=digest),
                          lambda _: self.notice('Lesson page saved. Nothing was uploaded.', ACCENT))

        def checked_link():
            link = self.store.link(path)
            if self.store.inspect(link)['sha256'] != digest:
                raise ValueError('The package changed. Save a fresh copy before sharing.')
            return link

        def copy(link):
            try:
                self.root.clipboard_clear()
                self.root.clipboard_append(link)
            except tk.TclError:
                self.notice('Clipboard unavailable. Try again or share the saved file.', WARM)
            else:
                self.notice('Data link copied. Nothing was uploaded.', ACCENT)
        button(self.body, 'Save lesson page', card, True).pack(side='left', anchor='n')
        button(self.body, 'Copy data link', lambda: self.work('Preparing link…', checked_link, copy)).pack(side='left', anchor='n', padx=10)
        button(self.body, 'Done', self.home).pack(side='left', anchor='n')


def run(store, initial=None, *, groq=False):
    root = tk.Tk()
    Library(root, store, initial, groq=groq)
    root.mainloop()
