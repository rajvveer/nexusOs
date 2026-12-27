"""Review one proposed Guide step on Windows. This presenter never performs an action."""
import base64
import json
from pathlib import Path
import subprocess
import sys
import time


TIMEOUT = 55
MAX_PACKET = 6 << 20
MAX_REPLY = 1536  # 320 UTF-8 characters plus the JSON envelope fit in a Windows pipe.
SHOW_ONLY = ('point', 'done')
POSITIONS = ('point', 'click', 'double_click', 'right_click', 'drag')
LABELS = {'point': 'Look here', 'click': 'Click once', 'double_click': 'Double-click',
          'right_click': 'Right-click', 'drag': 'Drag with left button', 'type': 'Type text',
          'key': 'Press a key', 'scroll': 'Scroll', 'done': 'Review the result'}
BG, PANEL, INK, MUTED, MINT = '#11161f', '#1c2533', '#f0f4fa', '#b7c7d9', '#6ae5cb'
GOLD = '#ffc286'


def _packet(image, step):
    if (not isinstance(image, bytes) or len(image) > 4 << 20
            or not image.startswith(b'\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR')):
        raise ValueError('Invalid frame.')
    width, height = int.from_bytes(image[16:20], 'big'), int.from_bytes(image[20:24], 'big')
    if not 1 <= width <= 4096 or not 1 <= height <= 4096:
        raise ValueError('Invalid frame dimensions.')
    if not isinstance(step, dict) or not isinstance(step.get('action'), str) or step['action'] not in LABELS:
        raise ValueError('Unknown action.')
    action, reason = step['action'], step.get('reason')
    if not isinstance(reason, str) or not reason.strip() or not reason.isprintable() or len(reason) > 350:
        raise ValueError('Invalid reason.')
    fields = {'action', 'reason'}
    if action in POSITIONS:
        axes = [('x', width), ('y', height)]
        if action == 'drag':
            axes.extend([('end_x', width), ('end_y', height)])
        for name, limit in axes:
            fields.add(name)
            if type(step.get(name)) is not int or not 0 <= step[name] < limit:
                raise ValueError('Target outside frame.')
        if action == 'drag' and (step['x'], step['y']) == (step['end_x'], step['end_y']):
            raise ValueError('Drag needs two distinct targets.')
    elif action != 'done':
        fields.add('value')
        value = step.get('value')
        if not isinstance(value, str) or not value.isascii() or not 1 <= len(value) <= 4096:
            raise ValueError('Invalid value.')
    if fields != step.keys():
        raise ValueError('Unexpected action fields.')
    packet = json.dumps(dict(step=step, png=base64.b64encode(image).decode('ascii'),
                             width=width, height=height)).encode('ascii') + b'\n'
    if len(packet) > MAX_PACKET:
        raise ValueError('Guide preview too large.')
    return packet


def _revision(goal):
    if not isinstance(goal, str) or not 1 <= len(goal) <= 320 or not goal.isprintable() or not goal.strip():
        raise ValueError('Enter a goal of 1 to 320 printable characters.')
    return json.dumps(['revise', goal], ensure_ascii=False).encode('utf8') + b'\n'


def review(image: bytes, step: dict, cancel) -> str | tuple[str, str]:
    """'next' approves just this action. A replacement goal never approves an action."""
    from nexus_ghost_consent import _start, _stop, _deliver, _check
    child = None
    deadline = time.monotonic() + TIMEOUT
    try:
        _check(cancel, deadline)
        data = _packet(image, step)
        _check(cancel, deadline)
        child = _start([sys.executable, '-I', '-B', str(Path(__file__).resolve()), '--preview'], subprocess.PIPE)
        _deliver(child, data, cancel, deadline)
        while child.poll() is None:
            _check(cancel, deadline)
            cancel.wait(.05)
        _check(cancel, deadline)
        if child.returncode == 0:
            reply = child.stdout.read(MAX_REPLY + 1)
            _check(cancel, deadline)
            if reply == b'APPLY\n':
                return 'apply'
            if reply == b'NEXT\n' and step['action'] not in SHOW_ONLY:
                return 'next'
            if len(reply) <= MAX_REPLY and reply.startswith(b'["revise", '):
                pair = json.loads(reply.decode('utf8'))
                if isinstance(pair, list) and len(pair) == 2 and _revision(pair[1]) == reply:
                    _check(cancel, deadline)
                    return 'revise', pair[1]
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError):
        pass
    finally:
        _stop(child)
    return 'stop'


def _mark(canvas, x, y, accent=MINT):
    """Contrasting inner and outer strokes stay visible over light and dark apps."""
    for color, width in [(BG, 6), (accent, 3)]:
        canvas.create_oval(x - 15, y - 15, x + 15, y + 15, outline=color, width=width)
        for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1)):
            canvas.create_line(x + dx * 7, y + dy * 7, x + dx * 22, y + dy * 22, fill=color, width=width)
    canvas.create_oval(x - 3, y - 3, x + 3, y + 3, fill=accent, outline=BG, width=1)


def _scale(width, height, screen_w, screen_h):
    # Reserve room for the review card, footer, window chrome and taskbar.
    room_w = min(1280, max(240, screen_w - 392))
    room_h = min(800, max(180, screen_h - 222))
    return max(1, (width + room_w - 1) // room_w, (height + room_h - 1) // room_h)


def _closeup(tk, parent, frame, x, y, width, accent):
    """Show an exact 2x crop so nearby buttons can be distinguished at small sizes."""
    w, h = min(width, frame.width()), min(54, frame.height())
    left = min(max(0, x - w // 2), frame.width() - w)
    top = min(max(0, y - h // 2), frame.height() - h)
    crop = tk.PhotoImage(width=w * 2, height=h * 2)
    frame.tk.call(str(crop), 'copy', str(frame), '-from', left, top, left + w, top + h, '-zoom', 2, 2)
    detail = tk.Canvas(parent, bg=BG, highlightthickness=0, width=w * 2, height=h * 2)
    detail.pack(pady=(0, 14))
    detail.create_image(0, 0, anchor='nw', image=crop)
    detail.image = crop
    _mark(detail, (x - left) * 2 + 1, (y - top) * 2 + 1, accent=accent)


def _show_frame(tk, main, card, frame, step, scale):
    reduced = frame.subsample(scale, scale)
    view = tk.Canvas(main, bg=BG, highlightthickness=0, width=reduced.width(), height=reduced.height())
    view.pack(side='left', padx=(0, 16))
    view.create_image(0, 0, anchor='nw', image=reduced)
    view.image = reduced
    if step['action'] not in POSITIONS:
        return
    x, y = step['x'], step['y']
    if step['action'] != 'drag':
        _mark(view, x // scale, y // scale)
        _closeup(tk, card, frame, x, y, 134, MINT)
        return
    ex, ey = step['end_x'], step['end_y']
    for color, width in [(BG, 7), (GOLD, 3)]:
        view.create_line(x // scale, y // scale, ex // scale, ey // scale,
                         arrow='last', arrowshape=(24, 30, 10), fill=color, width=width)
    _mark(view, x // scale, y // scale)
    _mark(view, ex // scale, ey // scale, accent=GOLD)
    # Two 130 px crops and an 8 px gap fit in the same space as one regular close-up.
    pair = tk.Frame(card, bg=PANEL)
    pair.pack()
    for name, px, py, color in [('From', x, y, MINT), ('To', ex, ey, GOLD)]:
        column = tk.Frame(pair, bg=PANEL)
        column.pack(side='left', padx=(0, 8) if name == 'From' else 0)
        tk.Label(column, text=f'{name}  {px}, {py}', font=('Segoe UI', -13, 'bold'),
                 bg=PANEL, fg=color).pack(pady=(0, 10))
        _closeup(tk, column, frame, px, py, 65, color)


def _dialog(packet):
    import tkinter as tk
    step = packet['step']
    action = step['action']
    read_only = action in SHOW_ONLY
    root = tk.Tk()
    root.withdraw()
    root.title('Nexus Guide  /  Review one step')
    root.resizable(False, False)
    root.attributes('-topmost', True)
    root.configure(bg=BG, padx=20, pady=16)
    status = 2
    revising = False

    def finish(reply=None):
        nonlocal status
        if revising and reply in (b'APPLY\n', b'NEXT\n'):
            return
        if reply:
            sys.stdout.buffer.write(reply)
            sys.stdout.buffer.flush()
            status = 0
        root.destroy()

    root.protocol('WM_DELETE_WINDOW', finish)
    root.bind('<Escape>', lambda _: finish())
    root.after(TIMEOUT * 1000, finish)

    def label(parent, text, size, color, bold=False, **kwargs):
        return tk.Label(parent, text=text, bg=parent.cget('bg'), fg=color, anchor='w', justify='left',
                        font=('Segoe UI', -size, 'bold' if bold else 'normal'), **kwargs)

    def box(value, lines):
        row = tk.Frame(card, bg=BG)
        row.pack(fill='x', pady=(5, 12))
        text = tk.Text(row, height=lines, width=28, wrap='char', relief='flat', padx=8, pady=6,
                       bg=BG, fg=INK, font=('Consolas', -14), exportselection=False)
        scroll = tk.Scrollbar(row, command=text.yview)
        scroll.pack(side='right', fill='y')
        text.configure(yscrollcommand=scroll.set)
        text.pack(fill='x', expand=True)
        text.insert('1.0', ''.join(c if c.isprintable() or c == '\n' else ascii(c)[1:-1] for c in value))
        text.configure(state='disabled')

    frame = tk.PhotoImage(data=packet['png'], format='png')
    width, height = frame.width(), frame.height()
    if (width, height) != (packet['width'], packet['height']):
        root.destroy()
        return 2
    scale = _scale(width, height, root.winfo_screenwidth(), root.winfo_screenheight())
    title = tk.Frame(root, bg=BG)
    title.pack(fill='x', pady=(0, 12))
    label(title, 'Nexus Guide', 22, INK, True).pack(side='left')
    label(title, 'NexusOS only    /    One step', 14, MINT, True).pack(side='right')
    main = tk.Frame(root, bg=BG)
    main.pack(fill='x')
    card = tk.Frame(main, bg=PANEL, padx=16, pady=16)
    card.pack(side='right', fill='y')
    label(card, LABELS[action], 19, INK, True).pack(fill='x', pady=(0, 6))
    if action in POSITIONS and action != 'drag':
        label(card, f"X  {step['x']}     Y  {step['y']} px", 14, MINT, True).pack(fill='x', pady=(0, 10))
    _show_frame(tk, main, card, frame, step, scale)
    if 'value' in step:
        caption = {'type': 'Exact text in quotes', 'key': 'Key or shortcut', 'scroll': 'Direction'}[action]
        label(card, caption, 14, MINT, True).pack(fill='x')
        # Quoting makes leading/trailing spaces and control characters explicit.
        box(json.dumps(step['value']), 4 if action == 'type' else 2)
    label(card, 'Model explanation', 14, MUTED, True).pack(fill='x')
    box(step['reason'], 5)
    warning = ('This preview does not change your desktop.' if read_only else
               'Check the target and any sensitive information. The model can be wrong.')
    label(card, warning, 14, MUTED, wraplength=268).pack(fill='x')
    row = tk.Frame(root, bg=BG)
    row.pack(fill='x', pady=(14, 0))
    hint = ('Revise to try another goal.' if read_only else
            'Apply + next asks again before capturing a new frame.')
    label(row, hint, 14, MUTED, wraplength=232).pack(side='left')
    style = dict(font=('Segoe UI', -15, 'bold'), relief='flat', padx=12, pady=8)

    def revise():
        nonlocal revising
        revising = True
        row.destroy()
        # Replace the original controls in place. The preview stays visible but the
        # previous step can no longer be approved. No binding submits on Enter.
        edit = tk.Frame(root, bg=BG)
        edit.pack(fill='x', pady=(14, 0))
        info = label(edit, 'New goal. This step will be skipped.', 14, MUTED, wraplength=180)
        info.pack(side='left')
        field = tk.Entry(edit, width=18, bg=PANEL, fg=INK, insertbackground=INK, exportselection=False,
                         font=('Segoe UI', -15), relief='flat', highlightthickness=1, highlightcolor=MINT)
        field.pack(side='left', padx=12, ipady=7, fill='x', expand=True)

        def replace_goal():
            try:
                payload = _revision(field.get())
            except ValueError:
                info.configure(text='Use 1 to 320 printable characters.', fg=GOLD)
                field.focus_set()
                return
            finish(payload)

        tk.Button(edit, text='Use goal', command=replace_goal, bg=MINT, fg=BG, **style).pack(side='right')
        tk.Button(edit, text='Stop', command=finish, bg='#354357', fg=INK, **style).pack(side='right', padx=(0, 8))
        field.focus_set()

    allow = tk.Button(row, text='Close' if read_only else 'Apply', command=lambda: finish(b'APPLY\n'),
                      bg=MINT, fg=BG, **style)
    allow.pack(side='right')
    if not read_only:
        advance = tk.Button(row, text='Apply + next', command=lambda: finish(b'NEXT\n'),
                            bg='#21453f', fg=MINT, **style)
        advance.pack(side='right', padx=(0, 8))
    tk.Button(row, text='Revise', command=revise, bg='#354357', fg=INK, **style).pack(side='right', padx=(8, 8))
    if not read_only:
        stop = tk.Button(row, text='Stop', command=finish, bg='#354357', fg=INK, **style)
        stop.pack(side='right', padx=10)
        stop.focus_set()
    root.deiconify()
    root.mainloop()
    return status


if __name__ == '__main__':
    if sys.argv[1:] != ['--preview']:
        sys.exit(2)
    line = sys.stdin.buffer.readline(MAX_PACKET + 1)
    if len(line) > MAX_PACKET or not line.endswith(b'\n'):
        sys.exit(2)
    sys.exit(_dialog(json.loads(line)))
