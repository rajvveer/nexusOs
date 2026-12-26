"""Floating Ghost controls for a single Nexus Fork display. JSON lines over private pipes."""
import ctypes as c
from ctypes import wintypes as w
import json
import os
from pathlib import Path
from queue import Empty, Queue
import sys
from threading import Event, Thread
from time import monotonic
import tkinter as tk

if __name__ == '__main__':
    sys.path.insert(0, str(Path(__file__).resolve().parent))
from nexus_ghost_surface import Surface, WIDTH, BG, INK, MINT, ORANGE, KEY_COLOR
from nexus_ghost_glass import Glass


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
        self.glass = Glass()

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
        win.update_idletasks()
        hwnd = w.HWND(self.u.GetAncestor(w.HWND(win.winfo_id()), 2))
        if not marker:
            self.glass.apply(hwnd.value, x, y, width, height, 33)
        if win.state() == 'withdrawn':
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


class Bar(Surface):
    def __init__(self, root, windows, send):
        self.root, self.windows, self.send = root, windows, send
        self.events, self.visible, self.closed = Queue(), Event(), Event()
        self.ready = self.busy = self.stopping = self.listening = False
        self.top = True
        self.motion = Takeover()
        self.point = self.bounds = None
        root.withdraw()
        root.title('Nexus Ghost')
        root.overrideredirect(True)
        root.attributes('-topmost', True)
        root.configure(bg=KEY_COLOR, highlightthickness=0)
        if sys.platform == 'win32':
            root.attributes('-transparentcolor', KEY_COLOR)
        root.protocol('WM_DELETE_WINDOW', self.close)
        root.bind('<Escape>', lambda _: self.escape())
        if not windows.glass.opaque:
            root.attributes('-alpha', .88)
        self.mount()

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
        if not self.ready or self.stopping or self.listening or self.compact:
            return
        prompt = self.entry.get().strip()
        if not prompt or len(prompt) > 320 or not prompt.isprintable():
            self.message('Use 1 to 320 printable characters.', ORANGE)
            return
        self.editing = self.menu_open = self.info_open = False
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
        if self.ready and not self.busy and not self.compact:
            self.clear_mark()
            self.editing = self.menu_open = self.info_open = False
            self.busy = self.listening = True
            self.levels, self.partial = [], ''
            self.message('Ready')
            self.controls()
            request = dict(type='voice')
            if not self.fast.get():
                request['fast'] = False
            self.output(request)

    def escape(self):
        if self.busy:
            self.stop()
        elif self.info_open or self.menu_open:
            self.dismiss_panels()
        elif self.ready:
            self.editing = False
            self.clear_answer()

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
        self.windows.glass.hide()
        self.root.quit()

    def receive(self, event):
        if isinstance(event, tuple):
            kind, enabled = event
            if kind == 'shortcut':
                self.shortcut = 'Ctrl+Shift+J' if enabled else 'Esc to stop'
                self.render()
            elif self.visible.is_set() and self.windows.frame():
                if self.busy:
                    self.stop()
                else:
                    self.restore()
                    self.entry.focus_force()
            return
        kind = event.get('type')
        if kind == 'close':
            self.close(False)
        elif kind == 'ready':
            model, cloud = event.get('model'), event.get('cloud')
            if not isinstance(model, str) or not model.strip() or type(cloud) is not bool:
                return self.close(False)
            self.consent = (f'Run may send your request and up to 5 guest frames to {model}. '
                            '\n30s per task. API charges may apply.' if cloud else
                            'Local only. Up to 5 guest frames per task, 30s limit. '
                            '\nMic listens once. A single app command opens it directly.')
            self.ready = True
            self.message('Ready')
            self.controls()
        elif kind == 'mic' and self.listening and not self.stopping:
            level, words = event.get('level'), event.get('words')
            if type(level) is int and 0 <= level <= 100:
                self.levels = (self.levels + [level])[-4:]
            if isinstance(words, str) and words.isprintable():
                self.partial = words[:320]
            self.draw_voice()
        elif kind == 'status':
            self.busy = event.get('busy') is True
            was_listening = self.listening
            if not self.busy:
                self.stopping = self.listening = False
            if not self.stopping:
                text = event.get('text', '')
                # Aurora shows its own launch notice. Keep the mic pill in place.
                if was_listening and not self.busy and text.startswith('Opening '):
                    text = 'Ready'
                self.message(text, MINT if self.busy else INK)
                if not self.busy and text.startswith('Sent locally   '):
                    self.root.after(1800, self.clear_feedback, text)
            self.controls()
            if not self.busy and was_listening and self.editing and not self.compact:
                self.entry.focus_set()
        elif kind == 'draft' and not self.stopping:
            self.entry.delete(0, 'end')
            self.entry.insert(0, event['text'])
            self.editing = True
            self.placeholder()
            if self.visible.is_set() and not self.compact and self.windows.frame():
                self.entry.focus_set()
        elif kind == 'point' and self.busy and not self.stopping:
            self.point, self.expires = event, monotonic() + 1.3

    def clear_feedback(self, text):
        if self.status == text and not self.busy:
            self.message('Ready')

    def follow(self):
        frame = self.windows.frame()
        if not frame:
            if self.visible.is_set():
                self.windows.glass.hide()
                self.root.withdraw()
                self.ring.withdraw()
                self.visible.clear()
                self.bounds = None
            self.motion = Takeover()
            return
        guest, work, _ = frame
        width = min(WIDTH, work[2] - work[0])
        if width != getattr(self, 'max_width', WIDTH):
            self.max_width = width
            self.render()
        width, height = self._size
        now = monotonic()
        if self.point and now >= self.expires:
            self.clear_mark()
        mark = target(guest, self.point) if self.point else None
        x, y = self.dock_at.place(guest, work, width, height, self.top, avoid=mark)
        bounds = x, y, x + width, y + height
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
        windows.glass.close()
        root.destroy()
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
