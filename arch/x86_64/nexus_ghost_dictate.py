"""One user-initiated, offline dictation for Ghost Live. No recording is retained."""
from queue import Empty, SimpleQueue
import subprocess
import threading
import time

import nexus_ghost_consent as consent


# Whole phrases only. This vocabulary biases recognition, never repairs unrelated
# dictation by guessing the nearest command. The caller decides what it can run.
_APPS = ('files', 'file manager', 'notes', 'notepad', 'calculator', 'paint', 'settings',
         'system settings', 'help', 'desktop help', 'monitor', 'activity monitor', 'task manager',
         'taskmanager', 'calendar', 'terminal', 'about nexusos', 'photos', 'chrome', 'google chrome',
         'browser', 'launchpad', 'spotlight')
_COMMANDS = frozenset(
    phrase for app in _APPS
    for phrase in ('open ' + app, 'launch ' + app, app + ' kholo', app + ' khol do', app + ' open karo')
) | {
    'show desktop', 'show the desktop', 'desktop dikhao', 'show all windows', 'sab windows dikhao',
    'show all apps', 'saare apps dikhao', 'switch windows', 'window switch karo', 'next window',
    'previous window', 'snap left', 'snap right', 'left snap karo', 'right snap karo', 'maximize window',
    'window maximize karo', 'minimize window', 'window minimize karo', 'restore window',
    'previous workspace', 'next workspace', 'pichla workspace', 'agla workspace', 'zoom in', 'zoom out',
}

# Only the fixed vocabulary above goes into the script. Queue speech events on
# the PowerShell thread and keep audio inside the one-shot recognizer.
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
    if ($choice.Culture.TwoLetterISOLanguageName -eq 'en') {
        try {
            $phrases = '__DESKTOP_PHRASES__'.Split('|')
            $builder = [System.Speech.Recognition.GrammarBuilder]::new()
            $builder.Culture = $choice.Culture
            $builder.Append([System.Speech.Recognition.Choices]::new([string[]]$phrases))
            $grammar = [System.Speech.Recognition.Grammar]::new($builder)
            $grammar.Name = 'Desktop'
            $grammar.Priority = 10
            $engine.LoadGrammar($grammar)
        } catch {
            # Some installed engines support dictation only.
        }
    }
    $engine.InitialSilenceTimeout = [TimeSpan]::FromSeconds(6)
    $engine.BabbleTimeout = [TimeSpan]::FromSeconds(6)
    Register-ObjectEvent -InputObject $engine -EventName SpeechHypothesized -SourceIdentifier Partial
    Register-ObjectEvent -InputObject $engine -EventName RecognizeCompleted -SourceIdentifier Final
    Register-ObjectEvent -InputObject $engine -EventName AudioLevelUpdated -SourceIdentifier Level
    $writer = [IO.BinaryWriter]::new([Console]::OpenStandardOutput())
    $engine.SetInputToDefaultAudioDevice()
    $engine.RecognizeAsync([System.Speech.Recognition.RecognizeMode]::Single)
    # Kind 3 carries a single level byte. The initial zero signals readiness.
    $writer.Write([byte[]](3, 1, 0, 0))
    $writer.Flush()
    $meter = [Diagnostics.Stopwatch]::StartNew()
    $lastLevel = 0
    $lastTick = -80
    while ($true) {
        $item = Wait-Event -Timeout 8
        if (!$item) { exit 3 }
        Remove-Event -EventIdentifier $item.EventIdentifier
        if ($item.SourceIdentifier -eq 'Level') {
            $level = $item.SourceEventArgs.AudioLevel
            $tick = $meter.ElapsedMilliseconds
            if ($level -ne $lastLevel -and $tick - $lastTick -ge 80) {
                $writer.Write([byte[]](3, 1, 0, $level))
                $writer.Flush()
                $lastLevel = $level
                $lastTick = $tick
            }
            continue
        }
        $final = $item.SourceIdentifier -eq 'Final'
        if ($final -and ($item.SourceEventArgs.Error -or $item.SourceEventArgs.Cancelled)) { exit 4 }
        $result = $item.SourceEventArgs.Result
        $words = $result.Text
        if ([string]::IsNullOrWhiteSpace($words)) {
            if ($final) { exit 3 }
            continue
        }
        # 0 is tentative, 1 is a draft, 2 is a confident exact command.
        $kind = [byte]$final
        if ($final -and $result.Grammar.Name -eq 'Desktop') {
            $words = $words -replace '\btaskmanager\b', 'task manager'
            if ($result.Confidence -ge 0.78) { $kind = 2 }
        }
        $data = [Text.Encoding]::UTF8.GetBytes($words)
        if ($data.Length -gt 1280) { exit 5 }
        $writer.Write([byte]$kind)
        $writer.Write([uint16]$data.Length)
        $writer.Write($data)
        $writer.Flush()
        if ($final) { break }
    }
} catch {
    exit 4
} finally {
    Unregister-Event -SourceIdentifier Level -ErrorAction SilentlyContinue
    Unregister-Event -SourceIdentifier Partial -ErrorAction SilentlyContinue
    Unregister-Event -SourceIdentifier Final -ErrorAction SilentlyContinue
    if ($engine) { $engine.Dispose() }
}
exit 0
""".replace('__DESKTOP_PHRASES__', '|'.join(sorted(_COMMANDS)).replace("'", "''"))

_INVALID = 'No usable transcript. Try again.'
_SHORTER = 'Please dictate a shorter request (up to 320 characters).'


def _receive(worker, events):
    """Drain bounded binary packets while the caller watches for Stop."""
    levels = transcripts = 0
    try:
        while transcripts < 256:
            header = worker.stdout.read(3)
            if not header:
                events.put(worker.wait())
                return
            size = int.from_bytes(header[1:], 'little')
            if len(header) != 3 or header[0] > 3 or not 0 < size <= 1280:
                break
            data = worker.stdout.read(size)
            if len(data) != size:
                break
            if header[0] == 3:
                # At most one ready packet and 101 samples at 80 ms intervals.
                if size != 1 or data[0] > 100 or (levels == 0 and data[0] != 0) or levels >= 102:
                    break
                levels += 1
                events.put((3, data[0]))
                continue
            transcripts += 1
            events.put((header[0], data.decode('utf8')))
    except (OSError, ValueError, subprocess.SubprocessError):
        pass
    events.put(None)


def dictate(cancel, progress, *, on_command=None, on_level=None) -> str:
    """Return a draft. Notify on_level at readiness (0) and on changes (0..100)."""
    deadline = time.monotonic() + 8
    events = SimpleQueue()
    worker = reader = final = last = None
    command = False
    try:
        consent._check(cancel, deadline)
        worker = consent._speech(_DICTATE, subprocess.DEVNULL)
        reader = threading.Thread(target=_receive, args=(worker, events), name='Ghost dictation', daemon=True)
        reader.start()
        while True:
            consent._check(cancel, deadline)
            try:
                event = events.get(timeout=.04)
            except Empty:
                continue
            consent._check(cancel, deadline)
            if isinstance(event, int):
                if event == 3:
                    raise RuntimeError('No speech detected. Try again.')
                if event == 5:
                    raise RuntimeError(_SHORTER)
                if event:
                    raise RuntimeError('Check your microphone and installed Windows offline speech language.')
                if final is None:
                    raise RuntimeError(_INVALID)
                if command and on_command is not None:
                    on_command(final)
                return final
            if event is None or final is not None:
                raise RuntimeError(_INVALID)
            kind, payload = event
            if kind == 3:
                if on_level is not None:
                    on_level(payload)
                continue
            text = payload
            if len(text) > 320:
                raise RuntimeError(_SHORTER)
            if not text.isprintable() or not text.strip():
                raise RuntimeError(_INVALID)
            text = text.strip()
            if kind:
                command = kind == 2
                if command and text.lower() not in _COMMANDS:
                    raise RuntimeError(_INVALID)
                final = text
            elif text != last:
                progress(text)
                last = text
    except PermissionError:
        raise RuntimeError('Dictation stopped after 8 seconds. Try a shorter request.') from None
    finally:
        consent._stop(worker)
        if reader is not None and reader.is_alive():
            reader.join(timeout=1)
