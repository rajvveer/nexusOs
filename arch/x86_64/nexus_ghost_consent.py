"""One-use host permission for a NexusOS guest frame, dictation or API send.

The presenter has no capture or recognition APIs. The caller owns both children,
so closing the prompt or cancelling a request also stops the microphone worker.
"""
import base64
import json
import os
from pathlib import Path
from queue import Empty, Queue
import subprocess
import sys
import threading
import time

_MAX_PACKET = 6 << 20


# This script is constant. No question, transcript or guest text enters the shell.
_DICTATE = r"""
$ErrorActionPreference = 'Stop'
$engine = $null
try {
    Add-Type -AssemblyName System.Speech
    $choices = [System.Speech.Recognition.SpeechRecognitionEngine]::InstalledRecognizers()
    $choice = $choices | Where-Object { $_.Culture.Name -eq 'en-US' } | Select-Object -First 1
    if (!$choice) { $choice = $choices | Select-Object -First 1 }
    if (!$choice) { exit 4 }
    $engine = [System.Speech.Recognition.SpeechRecognitionEngine]::new($choice)
    $engine.LoadGrammar([System.Speech.Recognition.DictationGrammar]::new())
    $engine.SetInputToDefaultAudioDevice()
    $engine.InitialSilenceTimeout = [TimeSpan]::FromSeconds(6)
    $engine.BabbleTimeout = [TimeSpan]::FromSeconds(6)
    $result = $engine.Recognize([TimeSpan]::FromSeconds(8))
    if (!$result -or !$result.Text.Trim()) { exit 3 }
    $bytes = [Text.Encoding]::UTF8.GetBytes($result.Text.Trim())
    if ($bytes.Length -gt 450) { exit 5 }
    [Console]::OpenStandardOutput().Write($bytes, 0, $bytes.Length)
} catch {
    exit 4
} finally {
    if ($engine) { $engine.Dispose() }
}
"""


_SPEAK = r"""
$ErrorActionPreference = 'Stop'
$speaker = $null
try {
    Add-Type -AssemblyName System.Speech
    $bytes = [Convert]::FromBase64String([Console]::ReadLine())
    $text = [Text.Encoding]::UTF8.GetString($bytes)
    $speaker = [System.Speech.Synthesis.SpeechSynthesizer]::new()
    $speaker.SetOutputToDefaultAudioDevice()
    $speaker.Speak($text)
} catch {
    exit 4
} finally {
    if ($speaker) { $speaker.Dispose() }
}
"""


def _start(argv, stdin):
    try:
        return subprocess.Popen(argv, stdin=stdin, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    except OSError:
        raise RuntimeError('Ghost permission or Windows speech is unavailable.') from None


def _speech(script, stdin):
    if sys.platform != 'win32':
        raise RuntimeError('Offline speech requires Windows.')
    import ctypes
    directory = ctypes.create_unicode_buffer(1024)
    if not 0 < ctypes.windll.kernel32.GetSystemDirectoryW(directory, len(directory)) < len(directory):
        raise RuntimeError('Windows PowerShell is unavailable.')
    powershell = Path(directory.value) / 'WindowsPowerShell/v1.0/powershell.exe'
    return _start([str(powershell), '-NoLogo', '-NoProfile', '-NonInteractive', '-WindowStyle', 'Hidden',
                   '-Command', script], stdin)


def _recognizer():
    return _speech(_DICTATE, subprocess.DEVNULL)


def _stop(process):
    if process is None:
        return
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=1)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
    for stream in (process.stdin, process.stdout):
        if stream is not None:
            try:
                stream.close()
            except BrokenPipeError:
                pass  # A cancelled child can leave buffered input behind.


def _check(cancel, deadline):
    if cancel.is_set():
        raise InterruptedError('Ghost request cancelled.')
    if time.monotonic() >= deadline:
        raise PermissionError('Ghost permission timed out.')


def _deliver(process, data, cancel, deadline):
    """Allow cancellation even when a child stalls while reading the pipe."""
    outcome = Queue(maxsize=1)

    def write():
        try:
            process.stdin.write(data)
            process.stdin.flush()
            outcome.put(True)
        except (OSError, ValueError):
            outcome.put(False)

    threading.Thread(target=write, daemon=True).start()
    while True:
        _check(cancel, deadline)
        try:
            if not outcome.get(timeout=.05):
                raise BrokenPipeError()
            return
        except Empty:
            pass


def speak(text, cancel):
    """Read up to 700 characters of an answer aloud using Windows offline speech."""
    if not isinstance(text, str) or not text.strip() or '\0' in text:
        raise ValueError('No text to read aloud.')
    deadline = time.monotonic() + 60
    _check(cancel, deadline)
    speaker = _speech(_SPEAK, subprocess.PIPE)
    try:
        data = base64.b64encode(text[:700].encode('utf8')) + b'\n'
        _deliver(speaker, data, cancel, deadline)
        while speaker.poll() is None:
            _check(cancel, deadline)
            cancel.wait(.05)
        _check(cancel, deadline)
        if speaker.returncode:
            raise RuntimeError('Windows speech failed. Check your offline voice and audio output.')
    except InterruptedError:
        raise
    except PermissionError:
        raise RuntimeError('Read aloud stopped after 60 seconds.') from None
    except (OSError, UnicodeError):
        raise RuntimeError('Could not read the answer aloud.') from None
    finally:
        _stop(speaker)


def _listen(prompt, cancel, deadline):
    _check(cancel, deadline)
    if prompt.poll() is not None:
        raise PermissionError('Dictation cancelled.')
    worker = _recognizer()
    try:
        stop = min(deadline, time.monotonic() + 10)
        while worker.poll() is None:
            _check(cancel, stop)
            if prompt.poll() is not None:
                raise PermissionError('Dictation cancelled.')
            cancel.wait(.05)
        _check(cancel, stop)
        if worker.returncode == 3:
            raise PermissionError('No speech detected. Try again.')
        if worker.returncode == 5:
            raise RuntimeError('Please ask a shorter question.')
        if worker.returncode != 0:
            raise RuntimeError('Check your microphone and installed Windows offline speech language.')
        data = worker.stdout.read(451)
        text = data.decode('utf-8').strip()
        if not text or len(data) > 450 or not text.isprintable():
            raise RuntimeError('No usable transcript. Try a short question.')
        return text
    finally:
        _stop(worker)


def _details(kind, destination, prompt, context, image):
    if not isinstance(destination, str) or len(destination) > 192 or not (
            destination.isascii() and destination.isprintable()):
        raise ValueError('Invalid destination.')
    if kind == 'api':
        if (not destination.strip() or not isinstance(prompt, str) or not prompt.strip()
                or not isinstance(context, str) or len(prompt.encode()) > 4096 or len(context.encode()) > 65536
                or '\0' in prompt + context):
            raise ValueError('Invalid API preview.')
    elif prompt or context or image is not None:
        raise ValueError('Data is only reviewed at the send step.')
    encoded = None
    if image is not None:
        if (not isinstance(image, bytes) or not image.startswith(b'\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR')
                or len(image) > 4 << 20 or not 1 <= int.from_bytes(image[16:20], 'big') <= 4096
                or not 1 <= int.from_bytes(image[20:24], 'big') <= 4096):
            raise ValueError('Invalid NexusOS frame.')
        encoded = base64.b64encode(image).decode('ascii')
    if not destination:
        return None
    data = json.dumps(dict(destination=destination, prompt=prompt, context=context, image=encoded)).encode() + b'\n'
    if len(data) > _MAX_PACKET:
        raise ValueError('API preview too large.')
    return data


def request(kind: str, cancel: threading.Event, *, destination='', prompt='', context='', image=None) -> str:
    """Return 'yes' for one approved frame or API send, or a reviewed transcript."""
    if kind not in ('screen', 'voice', 'api'):
        raise ValueError('Unknown permission.')
    deadline = time.monotonic() + 40
    _check(cancel, deadline)
    details = _details(kind, destination, prompt, context, image)
    dialog = None
    try:
        argv = [sys.executable, '-I', '-B', str(Path(__file__).resolve()), '--permission', kind]
        dialog = _start(argv + (['--details'] if details else []), subprocess.PIPE)
        if details:
            _deliver(dialog, details, cancel, deadline)
        signals = Queue(maxsize=2)

        def read_signals():
            for _ in range(2):
                try:
                    signal = dialog.stdout.readline(32)
                except (OSError, ValueError):
                    signal = b''
                signals.put(signal)
                if signal != b'RECORD\n':
                    break

        threading.Thread(target=read_signals, daemon=True).start()
        transcript = None
        while True:
            _check(cancel, deadline)
            try:
                signal = signals.get(timeout=.05)
            except Empty:
                continue
            if kind == 'voice' and signal == b'RECORD\n' and transcript is None:
                transcript = _listen(dialog, cancel, deadline)
                _deliver(dialog, base64.b64encode(transcript.encode('utf-8')) + b'\n', cancel, deadline)
                continue
            status = dialog.wait(timeout=1)
            _check(cancel, deadline)
            if status == 2:
                raise PermissionError('Permission declined.')
            if status or signal != b'APPROVED\n' or (kind == 'voice' and transcript is None):
                raise RuntimeError('Ghost could not confirm your permission.')
            return transcript if kind == 'voice' else 'yes'
    except (InterruptedError, PermissionError):
        raise
    except BrokenPipeError:
        raise PermissionError('Permission dialog closed.') from None
    except (OSError, subprocess.SubprocessError, UnicodeError):
        raise RuntimeError('Ghost permission or offline dictation is unavailable.') from None
    finally:
        _stop(dialog)


def _preview(parent, tk, details):
    def field(label, value, lines):
        tk.Label(parent, text=label, bg='#191f2b', fg='#6ae5cb',
                 font=('Segoe UI', -13, 'bold')).pack(anchor='w')
        group = tk.Frame(parent, bg='#11161f')
        group.pack(fill='x', pady=(4, 12))
        area = tk.Text(group, height=lines, width=64, wrap='word', relief='flat', padx=8, pady=6,
                       bg='#11161f', fg='#f0f4fa', font=('Consolas', -14), exportselection=False)
        scroll = tk.Scrollbar(group, command=area.yview)
        scroll.pack(side='right', fill='y')
        area.configure(yscrollcommand=scroll.set)
        area.pack(side='left', fill='x', expand=True)
        # Keep invisible direction changes and other controls visible in reviews.
        area.insert('1.0', ''.join(c if c.isprintable() or c in '\n\t' else ascii(c)[1:-1] for c in value))
        area.configure(state='disabled')

    field('Question', details['prompt'], 3)
    if details['context']:
        field('Included text and conversation', details['context'], 6 if not details['image'] else 3)
    if details['image']:
        frame = tk.PhotoImage(data=details['image'], format='png')
        step = max(1, (frame.width() + 499) // 500, (frame.height() + 179) // 180)
        thumb = frame.subsample(step, step)
        label = tk.Label(parent, image=thumb, bg='#11161f')
        label.image = thumb
        label.pack(pady=(0, 12))


def _dialog(kind, details):
    import tkinter as tk

    voice = kind == 'voice'
    destination = details.get('destination')
    root = tk.Tk()
    root.title('Nexus Ghost  /  One-time permission')
    root.resizable(False, False)
    root.attributes('-topmost', True)
    root.configure(bg='#191f2b', padx=26, pady=22)
    status = 2

    def finish(approve=False):
        nonlocal status
        if approve:
            sys.stdout.buffer.write(b'APPROVED\n')
            sys.stdout.buffer.flush()
            status = 0
        root.destroy()

    root.protocol('WM_DELETE_WINDOW', finish)
    root.bind('<Escape>', lambda _: finish())
    root.after(40000, finish)
    if voice:
        title, action = 'Dictate one question?', 'Listen once'
        detail = ('Use this PC’s microphone for up to 10 seconds. Windows will recognize speech offline. '
                  'Review the words before sharing them with NexusOS. ')
        if destination:
            detail += f'Ghost will ask separately before sending anything to {destination}.'
    elif kind == 'screen':
        title, action = 'Capture one NexusOS frame?', 'Allow one frame'
        detail = ('Only the NexusOS window will be captured. Hide private information first. '
                  'Guide may read labels with Windows offline text recognition. '
                  + (f'Review the frame before deciding whether to send it to {destination}.' if destination else
                     'Ghost uses Ollama on this PC and may read the frame with Windows offline text recognition.')
                  + ' Guide may also show this frame in a preview. Actions need separate approval.')
    else:
        title, action = 'Send this request online?', 'Send once'
        detail = f'{destination}\nThis data will leave your PC. API charges may apply.'
        if details['image']:
            detail += ' The full NexusOS frame shown below will be included.'
    heading = tk.Label(root, text=title, bg='#191f2b', fg='#f0f4fa', font=('Segoe UI', -22, 'bold'))
    heading.pack(anchor='w')
    body = tk.Label(root, text=detail, bg='#191f2b', fg='#c4d1e2', font=('Segoe UI', -16),
                    wraplength=510 if kind == 'api' else 425,
                    justify='left', anchor='w')
    body.pack(fill='x', pady=18)
    if kind == 'api':
        _preview(root, tk, details)
    row = tk.Frame(root, bg='#191f2b')
    row.pack(fill='x')
    style = dict(font=('Segoe UI', -15, 'bold'), relief='flat', padx=14, pady=7)
    decline = tk.Button(row, text='Cancel', command=finish, bg='#354357', fg='white', **style)
    decline.pack(side='left')
    decline.focus_set()
    allow = tk.Button(row, text=action,
                      command=lambda: listen() if voice else finish(True), bg='#6ae5cb', fg='#11161f', **style)
    allow.pack(side='right')

    def listen():
        allow.configure(state='disabled')
        decline.configure(text='Stop')
        decline.focus_set()
        heading.configure(text='Listening for one question')
        body.configure(text='Speak a short sentence. Stop cancels dictation and discards the result.')
        received = Queue()

        def read():
            # Avoid holding the buffered stdin lock when Stop exits the process.
            data = b''
            while len(data) < 1024 and not data.endswith(b'\n'):
                block = os.read(sys.stdin.fileno(), 1024 - len(data))
                if not block:
                    break
                data += block
            received.put(data if data.endswith(b'\n') else b'')

        def show():
            try:
                data = received.get_nowait()
            except Empty:
                root.after(60, show)
                return
            if not data:
                finish()
                return
            heading.configure(text='Share these words with NexusOS?')
            body.configure(text=base64.b64decode(data).decode('utf-8'))
            decline.configure(text='Cancel')
            decline.focus_set()
            allow.configure(text='Use transcript', state='normal', command=lambda: finish(True))

        sys.stdout.buffer.write(b'RECORD\n')
        sys.stdout.buffer.flush()
        threading.Thread(target=read, daemon=True).start()
        root.after(60, show)

    root.mainloop()
    return status


if __name__ == '__main__':
    if (len(sys.argv) not in (3, 4) or sys.argv[1] != '--permission'
            or sys.argv[2] not in ('screen', 'voice', 'api')):
        sys.exit(2)
    packet = {}
    if sys.argv[3:] == ['--details']:
        raw = sys.stdin.buffer.readline(_MAX_PACKET + 1)
        if len(raw) > _MAX_PACKET or not raw.endswith(b'\n'):
            sys.exit(2)
        packet = json.loads(raw)
    elif len(sys.argv) == 4 or sys.argv[2] == 'api':
        sys.exit(2)
    sys.exit(_dialog(sys.argv[2], packet))
