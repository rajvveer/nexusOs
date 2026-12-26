"""Glass controls for the Ghost command bar. The runtime only needs Tk and a local PNG."""
from pathlib import Path
import tkinter as tk
from tkinter import font

from nexus_ghost_float import FloatPosition

WIDTH, HEIGHT, MINI = 500, 66, (174, 52)
PILL = (294, 44)
KEY_COLOR = '#010203'
BG, INK, MUTED = '#303942', '#f7faff', '#d1dae5'
MINT, ORANGE, RED = '#90ffe4', '#ffdaa6', '#ffb2c5'
FONT, BOLD = 'Segoe UI', 'Segoe UI Semibold'
ICONS = ('mic', 'mute', 'sound', 'up', 'down', 'min', 'close', 'expand', 'stop', 'shield', 'more', 'send')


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
        width, height = ((42,42), (42,42), (42,42), (42,42), (66,26), (66,26), (32,32))[n]
        return self.part(n*68, 292, width, height)

    def compact_icon(self, name):
        # Native image buttons need the same pixels behind their transparent corners.
        result = tk.PhotoImage(master=self.sheet.tk, width=32, height=32)
        self.copy(result, 130, HEIGHT+10, 32, 32)
        if name == 'stop':
            self.copy(result, 0, 0, 32, 32, src=self.cap(6))
        self.copy(result, 0, 0, 32, 32, src=self.icon(name))
        self.cache[name] = result
        return result

    def circle(self, n, icon):
        key = (n,icon)
        if key not in self.cache:
            im = tk.PhotoImage(master=self.sheet.tk, width=42, height=42)
            self.copy(im, WIDTH-54, 12, 42, 42)
            self.copy(im, 0, 0, 42, 42, src=self.cap(n))
            self.copy(im, 0, 0, 32, 32, 5, 5, self.icon(icon))
            self.cache[key] = im
        return self.cache[key]

    def plate(self, width, height):
        if width == MINI[0]:
            return self.part(0, HEIGHT, *MINI)
        if (width,height) == (WIDTH,HEIGHT):
            return self.part(0,0,width,height)
        w = width // 2
        base = tk.PhotoImage(master=self.sheet.tk, width=width, height=height)
        for x, dx, length in ((0,0,w), (WIDTH-width+w,w,width-w)):
            self.copy(base, x,0,length,33,dx)
            self.copy(base, x,33,length,33,dx,height-33)
            if height > HEIGHT:
                base.tk.call(base, 'copy', self.sheet, '-from', x,32,x+length,33,
                             '-to', dx,33,dx+length,height-33)
        return base


class Surface:
    """View for Bar. No capture, microphone or model calls here."""
    def mount(self):
        root = self.root
        self.skin = skin = Skin(root)
        self.dock_at = FloatPosition()
        self.compact = self.editing = self.pill = False
        self._press = None
        self._layout = None
        self._size = WIDTH, HEIGHT
        self._tip = self._timer = None
        self.fast = tk.BooleanVar(root, True)
        self.speak = tk.BooleanVar(root, False)
        self.shortcut = 'Esc to stop'
        self.levels, self.partial = [], ''
        self.voice_font = font.Font(root=root, family=BOLD, size=-16)
        self.status, self.status_color = 'Connecting…', INK
        self.consent = ''
        self.menu_open = self.info_open = False
        self.canvas = tk.Canvas(root, bg=KEY_COLOR, width=WIDTH, height=HEIGHT, highlightthickness=0,
                                bd=0, relief='flat', takefocus=False)
        self.canvas.pack()
        self.canvas.bind('<ButtonPress-1>', self.begin_drag)
        self.canvas.bind('<B1-Motion>', self.drag)
        self.canvas.bind('<ButtonRelease-1>', self.end_drag)
        self.canvas.bind('<Motion>', self.cursor)
        self.canvas.bind('<Double-1>', self.double)
        root.bind('<Button-3>', lambda _: self.toggle_menu())
        self.body_font = font.Font(root=root, family=FONT, size=-14)
        self.caption_font = font.Font(root=root, family=FONT, size=-12)
        self.entry = tk.Entry(root, bg=BG, fg=INK, insertbackground=MINT, width=15,
                              relief='flat', bd=0, font=(FONT, -17), selectbackground='#31766f',
                              selectforeground='white', highlightthickness=0, exportselection=False)
        self.entry.bind('<Return>', lambda _: self.run())
        self.hint = tk.Label(self.entry, font=(FONT, -17), padx=0, pady=0, bg=BG, fg='#b9bdd0',
                             cursor='xterm', bd=0, anchor='w')
        self.hint.bind('<Button-1>', lambda _: self.entry.focus_set())
        self.entry.bind('<FocusIn>', lambda _: self.focus_entry())
        self.entry.bind('<ButtonPress-1>', lambda _: self.dismiss_panels())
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
        self.dock = button('Move down', self.move, 'down', hint='Switch between top and bottom')
        self.shrink = button('Collapse', self.collapse, 'min', hint='Minimize Ghost')
        self.dismiss = button('Close', self.close, 'close', hint='Close Ghost Live for this session')
        self.voice_btn = button('Dictate', self.voice, 'mic', hint='Speak once. Clear app requests open directly.')
        self.more = button('Options', self.toggle_menu, 'more')
        self.run_btn = button('Run', self.run, 'send')
        self.stop_btn = button('Stop', self.stop, 'stop')
        self.stop_btn.configure(image=skin.circle(3,'stop'))
        self.expand = button('Expand', self.restore, 'expand')
        self.mini_stop = button('Stop', self.stop, 'stop')
        self.expand.configure(image=skin.compact_icon('expand'))
        self.mini_stop.configure(image=skin.compact_icon('stop'))
        self.clear_reply = button('Dismiss', self.clear_answer, 'close')
        root.bind('<Control-comma>', lambda _: self.toggle_menu())
        self.controls()

    def toggle_menu(self):
        self.no_tip()
        self.compact = False
        self.menu_open = not (self.menu_open or self.info_open)
        self.info_open = False
        self.render()

    def dismiss_panels(self):
        if self.menu_open or self.info_open:
            self.menu_open = self.info_open = False
            self.render()

    def focus_entry(self):
        self.editing = True
        self.dismiss_panels()
        self.hint.place_forget()

    def clear_answer(self):
        self.menu_open = self.info_open = False
        self.message('Ready')

    def hint_for(self, widget, text, hover=False):
        self.no_tip()
        if widget == self.run_btn and widget['state'] == 'normal':
            widget.configure(image=self.skin.circle(1,'send'))
        if not hover:
            widget.configure(highlightthickness=1, highlightbackground=MINT, highlightcolor=MINT)
            self._tip = widget
        if self.menu_open:
            def show():
                self._timer = None
                self.canvas.itemconfigure('menu-title', state='hidden')
                self.canvas.create_text(26, 24 + (HEIGHT if self.top else 0), text=text, font=(BOLD, -13), anchor='w', fill=MINT, tags='hint')
            self._timer = self.root.after(280 if hover else 20, show)

    def no_tip(self):
        if self._timer:
            self.root.after_cancel(self._timer)
            self._timer = None
        if self._tip:
            self._tip.configure(highlightthickness=0)
            self._tip = None
        self.canvas.delete('hint')
        self.canvas.itemconfigure('menu-title', state='normal')
        if self.run_btn['state'] == 'normal':
            self.run_btn.configure(image=self.skin.circle(0,'send'))

    def cursor(self, event):
        self.canvas.configure(cursor='hand2' if self.compact else 'xterm' if self.pill else
                              'fleur' if event.x < 64 else '')

    def begin_drag(self, event):
        if self.bounds:
            self._press = (event.x_root, event.y_root, *self.bounds[:2], False)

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
        if clicked:
            if self.compact or self.pill:
                if self.listening:
                    self.stop()
                self.restore()
            elif getattr(event, 'x', 70) < 60:
                self.collapse()
            else:
                self.entry.focus_set()

    def double(self, event):
        self.dock_at.reset()
        self.top = True
        self.dock.configure(image=self.skin.icon('down'), text='Move down')
        self.render()

    def move(self):
        self.dock_at.reset()
        self.top = not self.top
        self.dock.configure(text='Move down' if self.top else 'Move up',
                            image=self.skin.icon('down' if self.top else 'up'))
        self.menu_open = self.info_open = False
        self.render()

    def privacy(self):
        self.no_tip()
        self.menu_open = False
        self.info_open = not self.info_open
        self.render()

    def collapse(self):
        self.menu_open = self.info_open = False
        self.no_tip()
        self.compact = True
        self.root.focus_set()
        self.controls()

    def restore(self):
        self.compact = self.menu_open = self.info_open = False
        self.editing = True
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
                               state='normal' if allow else 'disabled', image=self.skin.circle(0 if allow else 2,'send'))
        self.voice_btn.configure(state='normal' if self.ready and not self.busy else 'disabled')
        self.stop_btn.configure(state='normal' if self.busy and not self.stopping else 'disabled')
        self.hint.configure(text='Give a new instruction…' if self.busy else 'Ask Ghost…')
        self.placeholder()
        self.render()

    def draw_voice(self):
        canvas = self.canvas
        canvas.delete('voice')
        if not self.listening or self.compact:
            return
        width, height = self._size
        y = 22 if self.pill else 33 if self.top else height - 33
        left = 18 if self.pill else 65
        right = width - (80 if self.pill else 184)
        content = self.partial or ('Talk or type' if self.levels else 'Starting mic…')
        if self.stopping:
            content = 'Stopping…'
        # Keep partial words inside the field. The full draft is always editable.
        if self.voice_font.measure(content) > right - left:
            content = content[-50:]
            while content and self.voice_font.measure('…' + content) > right - left:
                content = content[1:]
            content = '…' + content
        canvas.create_text(left, y, anchor='w', text=content, font=self.voice_font,
                           fill='white', tags='voice')
        if self.levels and not self.stopping:
            # Four short vertical strokes reflect the most recent mic levels.
            for i, level in enumerate(([0] * 4 + self.levels)[-4:]):
                x = right + 12 + i*5
                amplitude = (2, 5, 4, 2)[i] + round(6 * (level / 100) ** .5)
                canvas.create_line(x, y-amplitude, x, y+amplitude, width=2, capstyle='round',
                                   fill='white', tags=('voice', 'wave'))

    def render(self):
        canvas, skin = self.canvas, self.skin
        extra = 0
        detail = self.status not in ('', 'Ready', 'Working…') and not self.listening
        quiet = self.ready and not (self.busy or self.editing or self.entry.get() or detail)
        self.pill = not (self.compact or self.menu_open or self.info_open) and (quiet or self.listening)
        width = MINI[0] if self.compact else PILL[0] if self.pill else getattr(self, 'max_width', WIDTH)
        if not self.compact:
            if self.menu_open:
                extra = 86
            elif self.info_open or detail:
                face = self.caption_font if self.info_open else self.body_font
                wrap = width - (128 if self.info_open else 78)
                content = self.consent if self.info_open else self.status
                obj = canvas.create_text(0, 0, text=content, width=wrap, font=face)
                _, y, _, end = canvas.bbox(obj)
                canvas.delete(obj)
                extra = end-y+27
        height = MINI[1] if self.compact else PILL[1] if self.pill else HEIGHT + extra
        key = width, height, self.top, self.compact, self.busy, self.listening, self.menu_open, self.info_open
        if self._layout != key:
            self._layout = key
            self._size = (width, height)
            canvas.configure(width=width, height=height)
            self.back = (skin.part(0, 342 + self.listening*44, *PILL) if self.pill else
                         skin.plate(width, height))
            canvas.delete('plate')
            canvas.create_image(0, 0, anchor='nw', image=self.back, tags='plate')
            canvas.tag_lower('plate')
            for button in self.controls_list:
                button.place_forget()
            if self.pill:
                self.entry.place_forget()
                action = self.stop_btn if self.listening else self.voice_btn
                action.configure(image=skin.part(300, 342 + self.listening*44, 34, 34))
                action.place(x=254, y=5, width=34, height=34)
            elif self.compact:
                self.entry.place_forget()
                action = self.mini_stop if self.busy else self.expand
                action.place(x=130, y=10, width=32, height=32)
            else:
                self.voice_btn.configure(image=skin.icon('mic'))
                self.stop_btn.configure(image=skin.circle(3,'stop'))
                # Keep the composer fixed when the top-docked bar opens downwards.
                row = 0 if self.top else extra
                body = HEIGHT if self.top else 0
                if self.menu_open:
                    self.normal.place(x=22, y=body+40, width=66, height=26)
                    self.quick.place(x=91, y=body+40, width=66, height=26)
                    for i,button in enumerate((self.read_aloud,self.shield,self.dock,self.shrink,self.dismiss)):
                        button.place(x=width-235+i*43, y=body+37, width=32, height=32)
                elif detail and not self.info_open and not self.busy:
                    self.clear_reply.place(x=width-52, y=body+7, width=32, height=32)
                self.more.place(x=width-138, y=row+17, width=32, height=32)
                if self.busy:
                    self.stop_btn.place(x=width-54, y=row+12, width=42, height=42)
                    if not self.listening:
                        self.run_btn.place(x=width-100, y=row+12, width=42, height=42)
                else:
                    self.voice_btn.place(x=width-98, y=row+17, width=32, height=32)
                    self.run_btn.place(x=width-54, y=row+12, width=42, height=42)
                if self.listening:
                    self.entry.place_forget()
                else:
                    self.entry.place(x=65, y=row+18, height=30, width=width-212)

        canvas.delete('info')
        self.draw_voice()
        def text(x,y,content,face,fill=INK,anchor='w',wrap=0,tags='info'):
            canvas.create_text(x,y,text=content,anchor=anchor,width=wrap,font=face,fill=fill,tags=tags)

        if self.pill:
            if not self.listening:
                text(18, 22, 'Control computer', self.voice_font, 'white')
            return
        row = 0 if self.top or self.compact else extra
        body = HEIGHT if self.top else 0
        canvas.create_image(29 if self.compact else 34, 26 if self.compact else row+33,
                            image=skin.part(180, HEIGHT, 44, 44), tags='info')
        if self.compact:
            state = 'Listening' if self.listening else 'Working' if self.busy else 'Ghost'
            if self.stopping:
                state = 'Stopping'
            text(53,25,state,(BOLD,-14 if self.busy else -16),MINT if self.busy else INK)
            return
        self.more.configure(image=skin.icon('more', self.menu_open or self.info_open))
        if extra:
            line = HEIGHT if self.top else extra
            canvas.create_line(24,line,width-24,line,fill='#505964',tags='info')
        if self.menu_open:
            text(26,23+body,'Ghost',(BOLD,-14),tags=('info','menu-title'))
            text(width-28,23+body,self.shortcut,self.caption_font,MUTED,'e')
        elif self.info_open:
            text(24,13+body,self.consent,self.caption_font,MUTED,'nw',width-128)
            text(width-24,13+body,self.shortcut,(BOLD,-12),MINT,'ne')
        elif detail:
            text(24,13+body,self.status,self.body_font,self.status_color,'nw',width-78)
