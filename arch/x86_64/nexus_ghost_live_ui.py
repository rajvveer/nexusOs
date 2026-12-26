"""Floating Ghost controls for a single Nexus Fork display. JSON lines over private pipes."""
import ctypes as c
from ctypes import wintypes as w
import json
import os
from queue import Empty, Queue
import sys
from threading import Event, Thread
from time import monotonic
import tkinter as tk

BG, PANEL, INK, MUTED = '#11161f', '#202a39', '#f0f4fa', '#a6b7cd'
MINT, ORANGE, RED = '#6ae5cb', '#ffc286', '#ff9fa7'
FONT = 'Segoe UI'
WIDTH = 648


def anchor(guest, work, width, height, top=False):
    """Center beside the bottom edge when it fits, otherwise inset from the edge."""
    x, y, right, bottom = guest
    left, up, end, down = work
    bx = max(left, min((x + right - width) // 2, end - width))
    by = y + 12 if top else bottom + 10
    if by + height > down and not top:
        by = min(bottom, down) - height - 12
    return bx, max(up, min(by, down - height))


def target(guest, point):
    x, y, right, bottom = guest
    px, py, width, height = (point.get(k) for k in ('x', 'y', 'width', 'height'))
    if (all(type(n) is int for n in (px, py, width, height))
            and 0 <= px < width and 0 <= py < height):
        return x + px * (right - x) // width, y + py * (bottom - y) // height


def contains(rect, xy, margin=0):
    x, y, right, bottom = rect
    return x - margin <= xy[0] < right + margin and y - margin <= xy[1] < bottom + margin


class Takeover:
    """Keep only a baseline. Give a pointer heading for the bar time to reach it."""
    def __init__(self):
        self.origin = self.since = None

    def moved(self, xy, guest, bar, now):
        if xy is None or not contains(guest, xy) or contains(bar, xy, margin=14):
            self.origin = self.since = None
        elif self.origin is None:
            self.origin = xy
        elif max(abs(xy[i] - self.origin[i]) for i in (0, 1)) < 10:
            self.since = None
        elif self.since is None:
            self.since = now
        elif now - self.since >= .12:
            return True
        return False


class MonitorInfo(c.Structure):
    _fields_ = [('size', w.DWORD), ('monitor', w.RECT), ('work', w.RECT), ('flags', w.DWORD)]


class Windows:
    def __init__(self, pid):
        self.pid, self.window = pid, None
        u = self.u = c.WinDLL('user32', winmode=0x800)
        u.GetForegroundWindow.restype = w.HWND
        u.GetAncestor.restype = w.HWND
        u.MonitorFromWindow.restype = w.HANDLE
        u.SetProcessDPIAware()

    def frame(self):
        """Only follow the foreground VM, or its last display while we have focus."""
        u = self.u
        active = u.GetForegroundWindow()
        owner = w.DWORD()
        u.GetWindowThreadProcessId(w.HWND(active), c.byref(owner))
        if owner.value == self.pid:
            if active != self.window:
                title = c.create_unicode_buffer(256)
                u.GetWindowTextW(w.HWND(active), title, len(title))
                # Same console selection as build.reveal_window. Exclude QEMU's monitor.
                if not title.value.startswith('QEMU') or '-0)' not in title.value:
                    return None
                self.window = active
        elif owner.value != os.getpid() or not self.window:
            return None
        hwnd = w.HWND(self.window)
        u.GetWindowThreadProcessId(hwnd, c.byref(owner))
        if owner.value != self.pid or not u.IsWindowVisible(hwnd) or u.IsIconic(hwnd):
            return None
        origin, rect = w.POINT(), w.RECT()
        info = MonitorInfo(c.sizeof(MonitorInfo))
        monitor = w.HANDLE(u.MonitorFromWindow(hwnd, 2))
        if not (u.ClientToScreen(hwnd, c.byref(origin)) and u.GetClientRect(hwnd, c.byref(rect))
                and rect.right and rect.bottom and u.GetMonitorInfoW(monitor, c.byref(info))):
            return None
        area = info.work
        guest = origin.x, origin.y, origin.x + rect.right, origin.y + rect.bottom
        return guest, (area.left, area.top, area.right, area.bottom), active == self.window

    def cursor(self):
        pt = w.POINT()
        if self.u.GetCursorPos(c.byref(pt)):
            return pt.x, pt.y

    def show(self, win, x, y, width, height, marker=False):
        # Tk accepts "+-N" for an absolute negative position on the second monitor.
        win.geometry(f'{width}x{height}+{x}+{y}')
        if win.state() == 'withdrawn':
            win.update_idletasks()
            hwnd = w.HWND(self.u.GetAncestor(w.HWND(win.winfo_id()), 2))
            style = self.u.GetWindowLongW(hwnd, -20)
            # WS_EX_NOACTIVATE during mapping, permanently click-through for the ring.
            self.u.SetWindowLongW(hwnd, -20, style | 0x08000000 | (0x80020 if marker else 0))
            win.deiconify()
            win.update_idletasks()
            if not marker:
                self.u.SetWindowLongW(hwnd, -20, style)

    def shortcuts(self, visible, closed, events):
        # Use a separate thread queue because Tk consumes thread messages in its event loop.
        registered, attempted = False, False
        msg = w.MSG()
        try:
            while not closed.wait(.035):
                if visible.is_set():
                    if not attempted:
                        attempted = True
                        registered = bool(self.u.RegisterHotKey(None, 1, 0x4006, ord('J')))
                        events.put(('shortcut', registered))
                    if registered and self.u.PeekMessageW(c.byref(msg), None, 0x312, 0x312, 1):
                        events.put(('press', True))
                elif attempted:
                    if registered:
                        self.u.UnregisterHotKey(None, 1)
                    registered = attempted = False
        finally:
            if registered:
                self.u.UnregisterHotKey(None, 1)


def read_events(stream, events):
    try:
        while True:
            line = stream.readline(8193)
            if not line or len(line) > 8192:
                break
            item = json.loads(line.decode('utf-8'))
            if not isinstance(item, dict) or item.get('type') == 'close':
                break
            events.put(item)
    except (ValueError, OSError, RecursionError):
        pass
    finally:
        events.put({'type': 'close'})


def emit(event):
    sys.stdout.buffer.write(json.dumps(event, ensure_ascii=False).encode('utf-8') + b'\n')
    sys.stdout.buffer.flush()


def button(parent, text, command, color=PANEL, ink=INK):
    b = tk.Button(parent, text=text, command=command, font=(FONT, -13, 'bold'), relief='flat',
                  padx=11, pady=5, bd=0, highlightthickness=0, cursor='hand2', fg=ink, bg=color,
                  disabledforeground='#8191a6', activebackground='#40516b', activeforeground=INK)
    b.bind('<Return>', lambda _: b.invoke())
    return b


class Bar:
    def __init__(self, root, windows, send):
        self.root, self.windows, self.send = root, windows, send
        self.events, self.visible, self.closed = Queue(), Event(), Event()
        self.ready = self.busy = self.stopping = self.listening = self.top = False
        self.motion = Takeover()
        self.point = self.bounds = None
        root.withdraw()
        root.title('Nexus Ghost')
        root.overrideredirect(True)
        root.attributes('-topmost', True)
        root.configure(bg=BG, highlightthickness=1, highlightbackground='#40516b', padx=12, pady=9)
        root.protocol('WM_DELETE_WINDOW', self.close)
        root.bind('<Escape>', lambda _: self.stop())

        head = tk.Frame(root, bg=BG)
        head.pack(fill='x')
        head.grid_columnconfigure(1, weight=1)
        tk.Label(head, text='●  Ghost', bg=BG, fg=MINT, font=(FONT, -16, 'bold')).grid(row=0, column=0)
        button(head, '×', self.close, BG, MUTED).grid(row=0, column=3)
        self.dock = button(head, 'Move up', self.move, BG, MUTED)
        self.dock.grid(row=0, column=2)
        self.status = tk.Label(head, bg=BG, anchor='w', justify='left', font=(FONT, -13))
        self.message('Connecting…')

        row = tk.Frame(root, bg=BG)
        row.pack(fill='x', pady=(5, 6))
        self.entry = tk.Entry(row, bg='#0d121b', fg=INK, insertbackground=MINT, bd=0, width=12,
                              font=(FONT, -15), highlightthickness=1, highlightbackground='#40516b',
                              highlightcolor=MINT, exportselection=False)
        self.entry.pack(side='left', expand=True, fill='x', ipady=6, padx=(0, 6))
        self.entry.bind('<Return>', lambda _: self.run())
        self.hint = tk.Label(self.entry, font=(FONT, -14), bg='#0d121b', fg=MUTED, cursor='xterm')
        self.hint.bind('<Button-1>', lambda _: self.entry.focus_set())
        self.entry.bind('<FocusIn>', lambda _: self.hint.place_forget())
        self.entry.bind('<FocusOut>', lambda _: self.placeholder())
        self.voice_btn = button(row, 'Dictate', self.voice)
        self.run_btn = button(row, 'Run', self.run, MINT, BG)
        self.stop_btn = button(row, 'Stop', self.stop, '#462830', RED)
        for b in (self.voice_btn, self.run_btn, self.stop_btn):
            b.pack(side='left', padx=(4, 0), fill='y')

        opts = tk.Frame(root, bg=BG)
        opts.pack(fill='x')
        self.fast = tk.BooleanVar(root, True)
        for title, value in (('Normal', False), ('Fast', True)):
            tk.Radiobutton(opts, text=title, variable=self.fast, value=value, indicatoron=False,
                           font=(FONT, -12, 'bold'), fg=INK, bg=PANEL, selectcolor='#205c56',
                           activebackground='#40516b', activeforeground=INK, padx=8, pady=3,
                           cursor='hand2', bd=0, relief='flat', offrelief='flat').pack(side='left')
        self.speak = tk.BooleanVar(root, False)
        self.read_aloud = tk.Checkbutton(opts, text='Read aloud', variable=self.speak,
                                         font=(FONT, -12), fg=INK, bg=BG, selectcolor=PANEL,
                                         activebackground=BG, activeforeground=MINT,
                                         cursor='hand2', bd=0, highlightthickness=0)
        self.read_aloud.pack(side='left', padx=(10, 0))
        self.shortcut = tk.Label(opts, text='Esc to stop', bg=BG, fg=MUTED, font=(FONT, -12))
        self.shortcut.pack(side='right')
        tk.Label(opts, text='Move mouse in VM to take over', fg=MUTED, bg=BG,
                 font=(FONT, -12)).pack(side='left', padx=8)
        self.consent = tk.Label(root, bg=BG, fg=ORANGE, wraplength=610, font=(FONT, -12),
                                justify='left', anchor='w')
        self.consent.pack(fill='x', pady=(4, 0))

        self.ring = tk.Toplevel(root)
        self.ring.withdraw()
        self.ring.overrideredirect(True)
        self.ring.attributes('-topmost', True)
        if sys.platform == 'win32':
            self.ring.attributes('-transparentcolor', '#010203')
        canvas = tk.Canvas(self.ring, width=40, height=40, bg='#010203', highlightthickness=0)
        canvas.pack()
        for ink, size in ((BG, 6), (MINT, 3)):
            canvas.create_oval(5, 5, 35, 35, outline=ink, width=size)
            canvas.create_oval(18, 18, 22, 22, outline=ink, width=size)
        self.controls()

    def message(self, text, color=INK):
        # Let longer replies use the full width. Bound line breaks so the controls
        # stay reachable even if a model sends hundreds of one-character lines.
        text = str(text)[:620]
        if text.count('\n') > 5:
            text = ' '.join(text.splitlines())
        expanded = len(text) > 62 or '\n' in text
        self.status.configure(text=text, fg=color, wraplength=610 if expanded else 396)
        if expanded:
            self.status.grid(row=1, column=0, columnspan=4, sticky='ew', padx=0)
        else:
            self.status.grid(row=0, column=1, columnspan=1, sticky='ew', padx=(10, 0))

    def move(self):
        self.top = not self.top
        self.dock.configure(text='Move down' if self.top else 'Move up')

    def placeholder(self):
        self.hint.place_forget()
        if not self.entry.get() and self.root.focus_get() != self.entry:
            self.hint.place(x=7, rely=.5, anchor='w')

    def controls(self):
        self.run_btn.configure(text='Steer' if self.busy and not self.listening else 'Run',
                               state='normal' if self.ready and not self.listening and not self.stopping else 'disabled')
        self.voice_btn.configure(state='normal' if self.ready and not self.busy else 'disabled')
        self.stop_btn.configure(state='normal' if self.busy and not self.stopping else 'disabled')
        self.hint.configure(text='Listening for one phrase…' if self.listening else
                            'Change direction…' if self.busy else 'Try “notes kholo” or “Ask what’s on screen”')
        self.placeholder()

    def output(self, event):
        try:
            self.send(event)
        except (OSError, ValueError):
            self.close(False)

    def clear_mark(self):
        self.point = None
        if self.ring.state() != 'withdrawn':
            self.ring.withdraw()

    def run(self):
        if not self.ready or self.stopping or self.listening:
            return
        prompt = self.entry.get().strip()
        if not prompt or len(prompt) > 320 or not prompt.isprintable():
            self.message('Use 1 to 320 printable characters.', ORANGE)
            return
        self.entry.delete(0, 'end')
        self.clear_mark()
        self.busy = True
        self.message('Working…', MINT)
        self.controls()
        request = dict(type='run', prompt=prompt, fast=self.fast.get())
        if self.speak.get():
            request['speak'] = True
        self.output(request)

    def voice(self):
        if self.ready and not self.busy:
            self.clear_mark()
            self.busy = self.listening = True
            self.message('Listening once… Stop to cancel.', MINT)
            self.controls()
            self.output(dict(type='voice'))

    def stop(self):
        self.clear_mark()
        if self.busy and not self.stopping:
            self.stopping = True
            self.message('Stopping…', ORANGE)
            self.controls()
            self.output(dict(type='stop'))

    def close(self, notify=True):
        if self.closed.is_set():
            return
        self.closed.set()
        self.visible.clear()
        self.clear_mark()
        if notify:
            self.output(dict(type='close'))
        self.root.quit()

    def receive(self, event):
        if isinstance(event, tuple):
            kind, enabled = event
            if kind == 'shortcut':
                self.shortcut.configure(text='Ctrl+Shift+J  ·  Focus / stop' if enabled else 'Esc to stop')
            elif self.visible.is_set() and self.windows.frame():
                if self.busy:
                    self.stop()
                else:
                    self.entry.focus_force()
            return
        kind = event.get('type')
        if kind == 'close':
            self.close(False)
        elif kind == 'ready':
            model, cloud = event.get('model'), event.get('cloud')
            if not isinstance(model, str) or not model.strip() or type(cloud) is not bool:
                return self.close(False)
            disclosure = (f'Run may send your request and up to 5 guest frames to {model}. '
                          'API charges may apply. 30s per Run or Steer.' if cloud else
                          'Local only  ·  No guest frames sent to a provider. 30s limit.')
            disclosure += ' Dictate records once. Review the draft before Run.'
            self.consent.configure(text=disclosure, fg=ORANGE if cloud else MUTED)
            self.ready = True
            self.message('Ready')
            self.controls()
        elif kind == 'status':
            self.busy = event.get('busy') is True
            if not self.busy:
                self.stopping = self.listening = False
            if not self.stopping:
                self.message(event.get('text', ''), MINT if self.busy else INK)
            self.controls()
        elif kind == 'draft' and not self.stopping:
            self.entry.delete(0, 'end')
            self.entry.insert(0, event['text'])
            self.placeholder()
        elif kind == 'point' and self.busy and not self.stopping:
            self.point, self.expires = event, monotonic() + 1.3

    def follow(self):
        frame = self.windows.frame()
        if not frame:
            if self.visible.is_set():
                self.root.withdraw()
                self.ring.withdraw()
                self.visible.clear()
                self.bounds = None
            self.motion = Takeover()
            return
        guest, work, _ = frame
        width, height = min(WIDTH, work[2] - work[0]), self.root.winfo_reqheight()
        x, y = anchor(guest, work, width, height, self.top)
        bounds = x, y, x + width, y + height
        now = monotonic()
        if self.point and now >= self.expires:
            self.clear_mark()
        mark = target(guest, self.point) if self.point else None
        if mark and contains(bounds, mark, 20):
            ax, ay = anchor(guest, work, width, height, not self.top)
            alternate = ax, ay, ax + width, ay + height
            if not contains(alternate, mark, 20):
                x, y, bounds = ax, ay, alternate
        if bounds != self.bounds:
            self.windows.show(self.root, x, y, width, height)
            self.bounds = bounds
            self.visible.set()
        # The text field normally retains focus after pressing Enter. The
        # frame check already requires the bar or its VM to be foreground.
        working = self.busy and not self.stopping and not self.listening
        xy = self.windows.cursor() if working else None
        if self.motion.moved(xy, guest, bounds, now):
            self.stop()
        if mark and not self.stopping and not contains(bounds, mark, 20):
            self.windows.show(self.ring, mark[0] - 20, mark[1] - 20, 40, 40, marker=True)
        elif self.ring.state() != 'withdrawn':
            self.ring.withdraw()

    def poll(self):
        while not self.closed.is_set():
            try:
                self.receive(self.events.get_nowait())
            except Empty:
                self.follow()
                self.root.after(40 if self.visible.is_set() else 100, self.poll)
                break


def main():
    if sys.platform != 'win32' or len(sys.argv) != 2 or not sys.argv[1].isdecimal():
        return 2
    windows = Windows(int(sys.argv[1]))
    root = tk.Tk()
    bar = Bar(root, windows, emit)
    # Separate buffer so an outstanding read cannot lock sys.stdin at interpreter exit.
    stream = open(sys.stdin.fileno(), 'rb', closefd=False)
    reader = Thread(target=read_events, args=(stream, bar.events), daemon=True)
    keys = Thread(target=windows.shortcuts, args=(bar.visible, bar.closed, bar.events), daemon=True)
    root.report_callback_exception = lambda *_: bar.close()
    try:
        reader.start()
        keys.start()
        emit(dict(type='connected'))
        root.after(0, bar.poll)
        root.mainloop()
    finally:
        bar.closed.set()
        keys.join(timeout=.2)
        root.destroy()
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
