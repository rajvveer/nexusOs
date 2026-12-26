"""Glass controls for the Ghost command bar. The runtime only needs Tk and a local PNG."""
from pathlib import Path
import tkinter as tk
from tkinter import font

from nexus_ghost_float import FloatPosition

WIDTH, HEIGHT, MINI = 640, 122, (174, 52)
BG, FIELD, INK, MUTED = '#22283b', '#161d30', '#f7faff', '#c2cbe1'
MINT, ORANGE, RED = '#90ffe4', '#ffdaa6', '#ffb2c5'
FONT, BOLD = 'Segoe UI', 'Segoe UI Semibold'
ICONS = ('mic', 'mute', 'sound', 'up', 'down', 'min', 'close', 'expand', 'stop', 'shield', 'grip')


class Skin:
    """Slice and cache the artwork. Text and input stay native at every size."""
    def __init__(self, root):
        self.sheet = tk.PhotoImage(master=root, file=str(Path(__file__).with_name('nexus_ghost_glass.png')))
        self.cache = {}

    def copy(self, dest, x, y, width, height, dx=0, dy=0, src=None):
        dest.tk.call(dest, 'copy', src or self.sheet, '-from', x, y, x+width, y+height, '-to', dx, dy)

    def part(self, x, y, width, height):
        key = x, y, width, height
        if key not in self.cache:
            result = tk.PhotoImage(master=self.sheet.tk, width=width, height=height)
            self.copy(result, *key)
            self.cache[key] = result
        return self.cache[key]

    def icon(self, name, lit=False):
        return self.part(ICONS.index(name)*32, 224+32*lit, 32, 32)

    def cap(self, n):
        width, height = ((74,36), (74,36), (74,36), (64,36), (66,26), (66,26), (32,32))[n]
        return self.part(n*80, 292, width, height)

    def compact_icon(self, name):
        # Native image buttons need the same pixels behind their transparent corners.
        result = tk.PhotoImage(master=self.sheet.tk, width=32, height=32)
        self.copy(result, 130, HEIGHT+10, 32, 32)
        if name == 'stop':
            self.copy(result, 0, 0, 32, 32, src=self.cap(6))
        self.copy(result, 0, 0, 32, 32, src=self.icon(name))
        self.cache[name] = result
        return result

    def plate(self, width, height):
        """Grow between the header and input, never stretch corners or glyphs."""
        if width == MINI[0]:
            return self.part(0, HEIGHT, *MINI)
        w = width // 2
        base = tk.PhotoImage(master=self.sheet.tk, width=width, height=height)
        for x, dx, length in ((0,0,w), (WIDTH-width+w,w,width-w)):
            self.copy(base, x,0,length,55,dx)
            extra = height - HEIGHT
            self.copy(base, x,55,length,HEIGHT-55,dx,55+extra)
            if extra:
                base.tk.call(base, 'copy', self.sheet, '-from', x,54,x+length,55,
                             '-to', dx,55,dx+length,55+extra)
        return base


class Surface:
    """View for Bar. No capture, microphone or model calls here."""
    def mount(self):
        root = self.root
        self.skin = skin = Skin(root)
        self.dock_at = FloatPosition()
        self.compact = False
        self._press = None
        self._layout = None
        self._size = WIDTH, HEIGHT
        self._tip = self._timer = None
        self.fast = tk.BooleanVar(root, True)
        self.speak = tk.BooleanVar(root, False)
        self.shortcut = 'Esc to stop'
        self.status, self.status_color = 'Connecting…', INK
        self.consent = ''
        self.info_open = False
        self.canvas = tk.Canvas(root, bg=BG, width=WIDTH, height=HEIGHT, highlightthickness=0,
                                bd=0, relief='flat', takefocus=False)
        self.canvas.pack()
        self.canvas.bind('<ButtonPress-1>', self.begin_drag)
        self.canvas.bind('<B1-Motion>', self.drag)
        self.canvas.bind('<ButtonRelease-1>', self.end_drag)
        self.canvas.bind('<Motion>', self.cursor)
        self.canvas.bind('<Double-1>', self.double)
        self.body_font = font.Font(root=root, family=FONT, size=-14)
        self.caption_font = font.Font(root=root, family=FONT, size=-12)
        self.entry = tk.Entry(root, bg=FIELD, fg=INK, insertbackground=MINT, width=15,
                              relief='flat', bd=0, font=(FONT, -16), selectbackground='#31766f',
                              selectforeground='white', highlightthickness=0, exportselection=False)
        self.entry.bind('<Return>', lambda _: self.run())
        self.hint = tk.Label(self.entry, font=(FONT, -15), padx=0, pady=0, bg=FIELD, fg='#b6c1dc',
                             cursor='xterm', bd=0, anchor='w')
        self.hint.bind('<Button-1>', lambda _: self.entry.focus_set())
        self.entry.bind('<FocusIn>', lambda _: self.hint.place_forget())
        self.entry.bind('<FocusOut>', lambda _: self.placeholder())
        self.controls_list = []

        def button(text, action, icon='', cap=None, hint=None, **extra):
            kind = extra.pop('kind', tk.Button)
            if kind != tk.Button:
                extra.update(indicatoron=False, offrelief='flat', selectcolor=BG)
            im = skin.icon(icon) if icon else skin.cap(cap)
            widget = kind(root, text=text, command=action, image=im, cursor='hand2', relief='flat',
                          font=(BOLD, -13), bd=0, padx=0, pady=0, bg=BG, activebackground=BG,
                          highlightthickness=0, compound='none' if icon else 'center',
                          fg=INK, activeforeground=INK, takefocus=True, **extra)
            self.controls_list.append(widget)
            widget.bind('<Return>', lambda _: widget.invoke())
            widget.bind('<FocusIn>', lambda _: self.hint_for(widget, hint or text))
            widget.bind('<FocusOut>', lambda _: self.no_tip())
            widget.bind('<Enter>', lambda _: self.hint_for(widget, hint or text, hover=True))
            widget.bind('<Leave>', lambda _: self.no_tip())
            widget.bind('<ButtonPress-1>', lambda _: self.no_tip())
            return widget

        self.normal = button('Normal', None, cap=5, kind=tk.Radiobutton, variable=self.fast, value=False,
                             selectimage=skin.cap(4), hint='Normal input speed')
        self.quick = button('Fast', None, cap=5, kind=tk.Radiobutton, variable=self.fast, value=True,
                            selectimage=skin.cap(4), hint='Fast input speed')
        self.shield = button('Privacy', self.privacy, 'shield', hint='Model, privacy and shortcut')
        self.read_aloud = button('Read aloud', None, 'mute', kind=tk.Checkbutton, variable=self.speak,
                                 selectimage=skin.icon('sound', True), hint='Read answers aloud')
        self.dock = button('Move up', self.move, 'up', hint='Switch between top and bottom')
        self.shrink = button('Collapse', self.collapse, 'min', hint='Minimize Ghost')
        self.dismiss = button('Close', self.close, 'close', hint='Close Ghost Live for this session')
        self.voice_btn = button('Dictate', self.voice, 'mic', hint='Dictate one phrase. Review before Run.')
        self.voice_btn.configure(bg=FIELD, activebackground=FIELD)
        self.run_btn = button('Run', self.run, cap=0, hint='Run or change direction')
        self.run_btn.configure(bg=FIELD, activebackground=FIELD, fg='#0a2a2b', activeforeground='#0a2a2b')
        self.stop_btn = button('Stop', self.stop, cap=3, hint='Stop the current task')
        self.stop_btn.configure(bg=FIELD, activebackground=FIELD, fg='#fff0f3')
        self.expand = button('Expand', self.restore, 'expand')
        self.mini_stop = button('Stop', self.stop, 'stop')
        self.expand.configure(image=skin.compact_icon('expand'))
        self.mini_stop.configure(image=skin.compact_icon('stop'))
        self.controls()

    def hint_for(self, widget, text, hover=False):
        self.no_tip()
        if self.compact:
            return
        if widget == self.run_btn and widget['state'] == 'normal':
            widget.configure(image=self.skin.cap(1))
        if widget == self.read_aloud:
            text += '  ·  ' + ('On' if self.speak.get() else 'Off')
        if not hover:
            widget.configure(highlightthickness=1, highlightbackground=MINT, highlightcolor=MINT)
            self._tip = widget

        def show():
            self._timer = None
            if self.compact:
                return
            self.canvas.itemconfigure('heading', state='hidden')
            self.canvas.create_text(60, 28, text=text, width=max(110, self._size[0]-380),
                                    font=(BOLD, -12), anchor='w', fill=MINT, tags='hint')
        self._timer = self.root.after(410 if hover else 20, show)

    def no_tip(self):
        if self._timer:
            self.root.after_cancel(self._timer)
            self._timer = None
        if self._tip:
            self._tip.configure(highlightthickness=0)
            self._tip = None
        self.canvas.delete('hint')
        self.canvas.itemconfigure('heading', state='normal')
        if self.run_btn['state'] == 'normal':
            self.run_btn.configure(image=self.skin.cap(0))

    def cursor(self, event):
        self.canvas.configure(cursor='hand2' if self.compact else 'fleur' if event.y < 54 else '')

    def begin_drag(self, event):
        if self.bounds and (self.compact or event.y < 54):
            self._press = (event.x_root, event.y_root, *self.bounds[:2], False)
        elif 56 <= event.y - (self._size[1] - HEIGHT) < 108:
            self.entry.focus_set()

    def drag(self, event):
        if not self._press:
            return
        x, y, bx, by, moved = self._press
        dx, dy = event.x_root - x, event.y_root - y
        if not moved and max(abs(dx), abs(dy)) < 4:
            return
        frame = self.windows.frame()
        if frame:
            self._press = (x, y, bx, by, True)
            self.dock_at.drag(bx+dx, by+dy, *frame[:2], *self._size)
            self.follow()

    def end_drag(self, event):
        clicked = self._press and not self._press[-1]
        self._press = None
        if clicked and self.compact:
            self.restore()

    def double(self, event):
        if not self.compact and event.y < 54:
            self.dock_at.reset()
            self.top = False
            self.dock.configure(image=self.skin.icon('up'), text='Move up')

    def move(self):
        self.dock_at.reset()
        self.top = not self.top
        self.dock.configure(text='Move down' if self.top else 'Move up',
                            image=self.skin.icon('down' if self.top else 'up'))

    def privacy(self):
        self.no_tip()
        self.info_open = not self.info_open
        self.render()

    def collapse(self):
        self.info_open = False
        self.no_tip()
        self.compact = True
        self.root.focus_set()
        self.controls()

    def restore(self):
        self.compact = False
        self.controls()
        self.entry.focus_set()

    def message(self, text, color=INK):
        text = str(text)[:620]
        self.status = ' '.join(text.splitlines()) if text.count('\n') > 5 else text
        self.status_color = color
        self.render()

    def placeholder(self):
        self.hint.place_forget()
        if not self.entry.get() and self.root.focus_get() != self.entry:
            self.hint.place(x=0, rely=.5, anchor='w', relwidth=1)

    def controls(self):
        allow = self.ready and not self.stopping and not self.listening and not self.compact
        self.run_btn.configure(text='Steer' if self.busy and not self.listening else 'Run',
                               state='normal' if allow else 'disabled', image=self.skin.cap(0 if allow else 2))
        self.voice_btn.configure(state='normal' if self.ready and not self.busy else 'disabled')
        self.stop_btn.configure(state='normal' if self.busy and not self.stopping else 'disabled')
        self.hint.configure(text='Listening for one phrase…' if self.listening else
                            'Give a new instruction…' if self.busy else 'Ask Ghost to do something…')
        self.placeholder()
        self.render()

    def render(self):
        canvas, skin = self.canvas, self.skin
        width = MINI[0] if self.compact else getattr(self, 'max_width', WIDTH)
        accent = ORANGE if self.stopping else MINT if self.ready else MUTED
        if self.listening:
            accent = RED
        detail = '\n' in self.status or self.body_font.measure(self.status) > min(128, width-497)
        shown = 'Listening' if self.listening else 'Working' if self.busy else 'Ready'
        state = self.status if not detail else shown
        if self.compact:
            state = 'Stopping' if self.stopping else shown if self.busy else 'Ghost'
        # A single text measurement path handles mixed scripts, line breaks and display scaling.
        def measure(text, face, wrap):
            obj = canvas.create_text(0, 0, text=text, width=wrap, font=face)
            _, y, _, end = canvas.bbox(obj)
            canvas.delete(obj)
            return end-y

        extra = 0
        if not self.compact:
            if self.info_open:
                extra = measure(self.consent, self.caption_font, width-150) + 14
            elif detail:
                extra = measure(self.status, self.body_font, width-54) + 10
        height = MINI[1] if self.compact else HEIGHT + extra
        key = (width, height, self.compact, self.busy, self.listening, extra)
        if self._layout != key:
            self._layout = key
            self._size = (width, height)
            canvas.configure(width=width, height=height)
            self.back = skin.plate(width, height)
            canvas.delete('plate')
            canvas.create_image(0, 0, anchor='nw', image=self.back, tags='plate')
            canvas.tag_lower('plate')
            for button in self.controls_list:
                button.place_forget()
            if self.compact:
                self.entry.place_forget()
                action = self.mini_stop if self.busy else self.expand
                action.place(x=130, y=10, width=32, height=32)
            else:
                self.expand.place_forget()
                self.shield.place(x=width-344, y=12, width=32, height=32)
                self.normal.place(x=width-303, y=15, width=66, height=26)
                self.quick.place(x=width-234, y=15, width=66, height=26)
                for i, button in enumerate((self.read_aloud, self.dock, self.shrink, self.dismiss)):
                    button.place(x=width-155+i*36, y=12, width=32, height=32)
                if self.busy:
                    self.stop_btn.place(x=width-88, y=64+extra, width=64, height=36)
                else:
                    self.voice_btn.place(x=width-140, y=66+extra, width=32, height=32)
                if not self.listening:
                    self.run_btn.place(x=width-(170 if self.busy else 98), y=64+extra, width=74, height=36)
                self.entry.place(x=34, y=68+extra, height=28, width=width-(218 if self.busy else 189))

        canvas.delete('info')
        def text(x, y, content, face, fill=INK, anchor='w', wrap=0, tags='info'):
            canvas.create_text(x, y, text=content, anchor=anchor, width=wrap, font=face, fill=fill, tags=tags)

        def dot(x, y, tags='info'):
            canvas.create_oval(x-4, y-4, x+4, y+4, outline='', fill=accent, tags=tags)

        canvas.create_image(29 if self.compact else 33, 26 if self.compact else 28,
                            image=skin.part(180, HEIGHT, 44, 44), tags='info')
        if self.compact:
            text(54, 25, state, (BOLD, -14 if self.busy else -16), accent if self.busy else INK)
            if not self.busy:
                dot(113, 26)
            return

        canvas.delete('hint')
        heading = ('info', 'heading')
        text(60, 27, 'Ghost', (BOLD, -18), tags=heading)
        self.shield.configure(image=skin.icon('shield', self.info_open))
        if 148 + self.caption_font.measure(state) * 1.15 < width-344:
            dot(126, 28, heading)
            text(138, 28, state, (FONT, -13), self.status_color if self.busy else MUTED, tags=heading)
        if width >= 620 and self.caption_font.measure(state) < 88:
            canvas.create_image(width-376, 28, image=skin.icon('grip'), tags='info')
        if self.info_open:
            text(27, 54, self.consent, self.caption_font, MUTED, 'nw', width-150)
            text(width-26, 54, self.shortcut, (BOLD, -12), MINT, 'ne')
        elif detail:
            text(27, 54, self.status, self.body_font, self.status_color, 'nw', width-54)
