"""One opt-in command bar for one NexusOS guest. No idle screen or audio capture."""
from contextlib import contextmanager, suppress
import json
from pathlib import Path
import re
import subprocess
import sys
import threading
import time

import nexus_ghost_guide as guide
from nexus_ghost_api import ApiModel
from nexus_ghost_consent import speak
from nexus_ghost_dictate import dictate
from nexus_ghost_ocr import LiveOCR
from nexus_ghost_preview import review


LIMIT = 5
SECONDS = 30
APPS = {'files': 'f', 'notes': 'n', 'calculator': 'c', 'paint': 'p', 'settings': 'i',
        'help': 'h', 'monitor': 'm', 'calendar': 'k', 'terminal': 't', 'about': 'a', 'photos': 'o'}
ALIASES = {'activity monitor': 'monitor', 'system settings': 'settings', 'desktop help': 'help',
           'calc': 'calculator', 'about nexusos': 'about', 'google chrome': 'chrome', 'browser': 'chrome'}
NO_CHROME = 'Chrome is missing from this desktop. Create a new Demo with the Chrome kit.'
# Only complete, user-entered desktop navigation commands qualify. No text,
# save, undo, clicks, model proposals or untrusted on-screen labels.
NAVIGATION = {'win', 'win+w', 'win+d', 'win+up', 'win+down', 'win+left', 'win+right',
              'ctrl+win+left', 'ctrl+win+right', 'win+plus', 'win+minus', 'alt+tab',
              'alt+shift+tab', 'ctrl+space', *(f'win+{n}' for n in range(1, 5)),
              *(f'win+shift+{n}' for n in range(1, 5))}


def direct(prompt, apps):
    """Compile the entire instruction or return nothing. Never execute a partial match."""
    normalized = ' '.join(prompt.lower().strip().rstrip('!.').split())
    parts = re.split(r'\s+(?:then|phir|fir|aur phir|and then)\s+', normalized)
    if len(parts) > LIMIT:
        return []
    result = []
    for part in parts:
        if apps:
            name = guide.open_target(part)
            name = ALIASES.get(name, name)
            if name in APPS or name == 'chrome':
                result.append(('launch', name))
                continue
        step = guide.shortcut(part)
        if not step or step['action'] != 'key' or step['value'] not in NAVIGATION:
            return []
        result.append(('key', step['value']))
    return result


def valid(prompt):
    return isinstance(prompt, str) and 0 < len(prompt) <= 320 and prompt.isprintable() and bool(prompt.strip())


class LiveSession:
    """One worker, one replaceable pending goal. Stop invalidates both immediately."""

    def __init__(self, bridge, emit, *, apps=False, chrome=False):
        self.bridge, self.emit, self.apps = bridge, emit, apps
        self.chrome = chrome
        self.cloud = isinstance(bridge.model, ApiModel)
        self.destination = bridge.model.provider + ' / ' + bridge.model.target(True) if self.cloud else 'Local'
        self.ocr = LiveOCR()
        self.changed = threading.Condition()
        self.closed = False
        self.connected = threading.Event()
        self.active = self.pending = None
        self.worker = threading.Thread(target=self._loop, name='Ghost Live', daemon=True)
        self.worker.start()

    def submit(self, event):
        kind = event.get('type')
        if kind not in ('run', 'voice', 'stop'):
            return
        with self.changed:
            if self.closed:
                return
            if self.active is not None:
                self.active.set()
            self.pending = None
            if kind == 'stop':
                if self.active is None:
                    self.emit(dict(type='status', busy=False, text='Stopped'))
            elif kind == 'run' and (not valid(event.get('prompt')) or type(event.get('fast')) is not bool):
                self.emit(dict(type='status', busy=False, text='Use 1 to 320 printable characters.'))
            else:
                self.pending = dict(event)
                self.changed.notify()

    def close(self):
        with self.changed:
            self.closed = True
            self.pending = None
            if self.active is not None:
                self.active.set()
            self.changed.notify()
        self.worker.join(3)
        self.ocr.close()

    def _loop(self):
        try:
            self.ocr.warmup()
        except (OSError, RuntimeError, InterruptedError):
            pass  # Native navigation still works without Windows OCR.
        while True:
            with self.changed:
                self.changed.wait_for(lambda: self.closed or self.pending is not None)
                if self.closed:
                    return
                task, self.pending = self.pending, None
                cancel = self.active = threading.Event()
            start = time.monotonic()
            timer = threading.Timer(SECONDS, cancel.set)
            timer.daemon = True
            timer.start()
            result = 'Stopped'
            try:
                if self.bridge.operation.acquire(blocking=False):
                    try:
                        result = self._perform(task, cancel)
                    finally:
                        self.bridge.operation.release()
                else:
                    result = 'Finish the current in-guest request first.'
            except (InterruptedError, PermissionError):
                pass
            except (RuntimeError, ValueError) as exc:
                result = str(exc)[:250]
            except Exception:
                result = 'Could not complete this step. Check the desktop and try again.'
            finally:
                timer.cancel()
            with self.changed:
                self.active = None
                if not self.closed and self.pending is None:
                    if cancel.is_set():
                        result = 'Time limit reached' if time.monotonic() - start >= SECONDS else 'Stopped'
                    self.emit(dict(type='status', busy=False, text=result))

    def _perform(self, task, cancel):
        def check():
            if cancel.is_set() or self.bridge.stop.is_set():
                raise InterruptedError()

        def status(text):
            check()
            self.emit(dict(type='status', busy=True, text=text))

        def launch(name, fast):
            check()
            if name == 'chrome':
                # Aurora reserves Super+Alt+C for Calculator. Chrome has its own shortcut.
                step = dict(action='key', value=guide.OPEN_KEYS['chrome'], reason='Open Chrome in NexusOS.')
                guide.execute(self.bridge.control, step, (1280, 800), cancel, fast=fast)
            else:
                guide.launch(self.bridge.control, APPS[name], cancel, fast=fast)

        if task['type'] == 'voice':
            def feedback(**detail):
                check()
                self.emit(dict(type='mic', **detail))

            heard = []
            words = dictate(cancel, lambda text: feedback(words=text), on_command=heard.append,
                            on_level=lambda level: feedback(level=level))
            check()
            if not valid(words):
                return 'No transcript selected'
            # An explicit launch in the final transcript is enough. An optional
            # grammar match must agree. Partial speech never dispatches input.
            steps = direct(words, self.apps) if not heard or heard == [words] else []
            if len(steps) == 1 and steps[0][0] == 'launch':
                name = steps[0][1]
                if name == 'chrome' and not self.chrome:
                    return NO_CHROME
                launch(name, task.get('fast') is not False)
                return 'Opening ' + ('Activity Monitor' if name == 'monitor' else name.title())
            self.emit(dict(type='draft', text=words))
            return 'Ready'

        def answer(text):
            check()
            text = text.strip()
            if len(text) > 620:
                text = text[:617] + '...'
            if task.get('speak') is True:
                status(text)
                try:
                    speak(text, cancel)
                except (ValueError, RuntimeError, OSError) as exc:
                    check()
                    return text[:490] + '  (' + str(exc)[:110] + ')'
            return text

        prompt, fast = task['prompt'], task['fast']
        steps = direct(prompt, self.apps)
        if ('launch', 'chrome') in steps and not self.chrome:
            return NO_CHROME
        for n, (action, value) in enumerate(steps):
            if n and cancel.wait(.20 if fast else .40):
                raise InterruptedError()
            status(f'{n + 1}/{len(steps)}   {action.title()} {value}')
            if action == 'launch':
                launch(value, fast)
            else:
                step = dict(action='key', value=value, reason='User requested desktop navigation.')
                # No coordinates in a keyboard action. Skip the screendump.
                guide.execute(self.bridge.control, step, (1280, 800), cancel, fast=fast)
        if steps:
            names = ['Activity Monitor' if v == 'monitor' else v for _, v in steps]
            return answer('Sent locally   ' + '  /  '.join(names))
        previous = []
        for n in range(LIMIT):
            if n and cancel.wait(.18 if fast else .4):
                raise InterruptedError()
            status(f'{n + 1}/{LIMIT}   Reading the NexusOS screen')
            frame = self.bridge._screen(cancel)
            size = guide.dimensions(frame)
            sent = False

            def approve(kind, token, *, destination, context, image, prompt):
                # A Run is scoped to this task and the exact captured frame. No
                # conversation, guest attachments or secondary API requests.
                nonlocal sent
                check()
                if (kind != 'api' or token is not cancel or context or image is not frame or sent
                        or not self.cloud or destination != self.destination):
                    return ''
                sent = True
                status(f'{n + 1}/{LIMIT}   Planning with {destination}')
                return 'yes'

            if re.match(r'(?i)^(ask[: ]|explain |samjha[o ]|batao |what |why |how )', prompt):
                # Questions are read-only, even if a model replies with an action.
                last = 0.0

                def progress(delta):
                    nonlocal last
                    if delta.strip() and time.monotonic() - last >= .08:
                        last = time.monotonic()
                        status(delta[:620])

                kwargs = {'approve': approve} if self.cloud else {}
                question = re.sub(r'(?i)^ask[: ]+', '', prompt)
                return answer(self.bridge._answer(question, cancel, image=frame, progress=progress, **kwargs))

            step = self.bridge._plan(prompt, frame, size, previous, cancel, extract=self.ocr.extract, approve=approve)
            check()
            if not step:
                return 'No clear action found. Try a more specific goal.'
            if 'x' in step:
                self.emit(dict(type='point', x=step['x'], y=step['y'], width=size[0], height=size[1]))
            if step['action'] in ('done', 'point'):
                return answer(step['reason'])
            status('Check the preview before applying this action')
            choice = review(frame, step, cancel)
            check()
            if isinstance(choice, tuple) and len(choice) == 2 and choice[0] == 'revise' and valid(choice[1]):
                # Editing in the preview is a draft, never approval for a new upload.
                self.emit(dict(type='draft', text=choice[1]))
                return 'Revised goal ready. Select Run to start.'
            if choice not in ('apply', 'next'):
                return 'Stopped'
            status('Applying ' + step['action'])
            guide.execute(self.bridge.control, step, size, cancel, fast=fast)
            if choice == 'apply':
                return answer('Sent to NexusOS   ' + step['action'])
            previous.append(guide.describe(step))
        return 'Five steps reached. Check the result before continuing.'


@contextmanager
def live_bar(bridge, pid, *, apps=False, chrome=False):
    """The UI process never receives the API key, image bytes or an input handle."""
    ui = Path(__file__).with_name('nexus_ghost_live_ui.py')
    child = subprocess.Popen([sys.executable, '-I', '-B', str(ui), str(pid)], stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                             creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    output = threading.Lock()

    def emit(event):
        with output:
            try:
                if child.poll() is not None:
                    raise BrokenPipeError()
                child.stdin.write(json.dumps(event, ensure_ascii=False).encode('utf8') + b'\n')
                child.stdin.flush()
            except (OSError, ValueError):
                # Stop any active task if the UI can no longer show its progress.
                active = session.active
                if active is not None:
                    active.set()
                if child.poll() is None:
                    with suppress(OSError):
                        child.terminate()

    session = LiveSession(bridge, emit, apps=apps, chrome=chrome)

    def receive():
        try:
            while True:
                line = child.stdout.readline(8193)
                if not line or len(line) > 8192:
                    break
                item = json.loads(line.decode('utf8'))
                if not isinstance(item, dict) or item.get('type') == 'close':
                    break
                if item.get('type') == 'connected':
                    session.connected.set()
                elif session.connected.is_set():
                    session.submit(item)
        except (OSError, ValueError, RecursionError):
            pass
        finally:
            session.close()

    pump = threading.Thread(target=receive, name='Ghost bar', daemon=True)
    try:
        pump.start()
        emit(dict(type='ready', model=session.destination, cloud=session.cloud))
        yield session
    finally:
        session.submit({'type': 'stop'})
        emit({'type': 'close'})
        try:
            child.wait(timeout=1)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait(timeout=2)
        pump.join(4)
        for pipe in (child.stdin, child.stdout):
            with suppress(OSError):
                pipe.close()
