"""One user-initiated, offline dictation for Ghost Live. No recording is retained."""
from queue import Empty, SimpleQueue
import subprocess
import threading
import time

import nexus_ghost_consent as consent


# Constant script. Queue the speech events on the PowerShell thread, without a
# callback running on the recognizer's thread. Only text leaves this process.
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
    $engine.InitialSilenceTimeout = [TimeSpan]::FromSeconds(6)
    $engine.BabbleTimeout = [TimeSpan]::FromSeconds(6)
    Register-ObjectEvent -InputObject $engine -EventName SpeechHypothesized -SourceIdentifier Partial
    Register-ObjectEvent -InputObject $engine -EventName RecognizeCompleted -SourceIdentifier Final
    $writer = [IO.BinaryWriter]::new([Console]::OpenStandardOutput())
    $engine.SetInputToDefaultAudioDevice()
    $engine.RecognizeAsync([System.Speech.Recognition.RecognizeMode]::Single)
    while ($true) {
        $item = Wait-Event -Timeout 8
        if (!$item) { exit 3 }
        Remove-Event -EventIdentifier $item.EventIdentifier
        $final = $item.SourceIdentifier -eq 'Final'
        if ($final -and ($item.SourceEventArgs.Error -or $item.SourceEventArgs.Cancelled)) { exit 4 }
        $words = $item.SourceEventArgs.Result.Text
        if ([string]::IsNullOrWhiteSpace($words)) {
            if ($final) { exit 3 }
            continue
        }
        $data = [Text.Encoding]::UTF8.GetBytes($words)
        if ($data.Length -gt 1280) { exit 5 }
        $writer.Write([byte]$final)
        $writer.Write([uint16]$data.Length)
        $writer.Write($data)
        $writer.Flush()
        if ($final) { break }
    }
} catch {
    exit 4
} finally {
    Unregister-Event -SourceIdentifier Partial -ErrorAction SilentlyContinue
    Unregister-Event -SourceIdentifier Final -ErrorAction SilentlyContinue
    if ($engine) { $engine.Dispose() }
}
exit 0
"""

_INVALID = 'No usable transcript. Try again.'
_SHORTER = 'Please dictate a shorter request (up to 320 characters).'


def _receive(worker, events):
    """Drain bounded binary packets while the caller watches for Stop."""
    try:
        for _ in range(256):
            header = worker.stdout.read(3)
            if not header:
                events.put(worker.wait())
                return
            size = int.from_bytes(header[1:], 'little')
            if len(header) != 3 or header[0] > 1 or not 0 < size <= 1280:
                break
            data = worker.stdout.read(size)
            if len(data) != size:
                break
            events.put((header[0], data.decode('utf8')))
    except (OSError, ValueError, subprocess.SubprocessError):
        pass
    events.put(None)


def dictate(cancel, progress) -> str:
    """Call only on a Voice button press. Report tentative words and return one final draft."""
    deadline = time.monotonic() + 8
    events = SimpleQueue()
    worker = reader = final = last = None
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
                return final
            if event is None or final is not None:
                raise RuntimeError(_INVALID)
            complete, text = event
            if len(text) > 320:
                raise RuntimeError(_SHORTER)
            if not text.isprintable() or not text.strip():
                raise RuntimeError(_INVALID)
            text = text.strip()
            if complete:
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
