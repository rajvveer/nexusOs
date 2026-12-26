"""Local Windows OCR for a single approved NexusOS frame. No files or network."""
import ctypes
from pathlib import Path
import subprocess
import sys
import threading
import time


TIMEOUT = 12
MAX_TEXT = 7600

# Constant PowerShell source. The only input is the raw PNG on the child pipe.
# Each line's target is the centre of the union of its word rectangles, in pixels.
_OCR = r"""
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Runtime.WindowsRuntime
$async = [System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
    $_.Name -eq 'AsTask' -and $_.IsGenericMethod -and $_.GetGenericArguments().Count -eq 1 -and
    $_.GetParameters().Count -eq 1 -and $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1'
} | Select-Object -First 1
function Resolve-Operation($operation, [Type]$resultType) {
    $task = $async.MakeGenericMethod($resultType).Invoke($null, @($operation))
    return $task.GetAwaiter().GetResult()
}
$decoderType = [Windows.Graphics.Imaging.BitmapDecoder, Windows.Graphics.Imaging, ContentType=WindowsRuntime]
$bitmapType = [Windows.Graphics.Imaging.SoftwareBitmap, Windows.Graphics.Imaging, ContentType=WindowsRuntime]
$engineType = [Windows.Media.Ocr.OcrEngine, Windows.Foundation, ContentType=WindowsRuntime]
$resultType = [Windows.Media.Ocr.OcrResult, Windows.Foundation, ContentType=WindowsRuntime]
$engine = $engineType::TryCreateFromUserProfileLanguages()
if (!$engine) {
    $language = $engineType::AvailableRecognizerLanguages | Select-Object -First 1
    if (!$language) { exit 3 }
    $engine = $engineType::TryCreateFromLanguage($language)
}
$memory = [System.IO.MemoryStream]::new()
[Console]::OpenStandardInput().CopyTo($memory)
$memory.Position = 0
$stream = [System.IO.WindowsRuntimeStreamExtensions]::AsRandomAccessStream($memory)
$decoder = Resolve-Operation ($decoderType::CreateAsync($decoderType::PngDecoderId, $stream)) $decoderType
$bitmap = Resolve-Operation ($decoder.GetSoftwareBitmapAsync()) $bitmapType
$result = Resolve-Operation ($engine.RecognizeAsync($bitmap)) $resultType
$builder = [Text.StringBuilder]::new()
foreach ($line in $result.Lines) {
    $left = $bitmap.PixelWidth
    $top = $bitmap.PixelHeight
    $right = $bottom = 0
    foreach ($word in $line.Words) {
        $r = $word.BoundingRect
        $left = [Math]::Min([double]$left, $r.X)
        $top = [Math]::Min([double]$top, $r.Y)
        $right = [Math]::Max([double]$right, $r.X + $r.Width)
        $bottom = [Math]::Max([double]$bottom, $r.Y + $r.Height)
    }
    if ($right -le $left -or $bottom -le $top) { continue }
    $x = [Math]::Floor(($left + $right) / 2)
    $y = [Math]::Floor(($top + $bottom) / 2)
    [void]$builder.AppendLine("[$x,$y] " + $line.Text)
    if ($builder.Length -ge 7600) { break }
}
$data = [Text.Encoding]::UTF8.GetBytes($builder.ToString())
[Console]::OpenStandardOutput().Write($data,0,[Math]::Min($data.Length, 7600))
"""


def _start():
    if sys.platform != 'win32':
        raise RuntimeError('Offline screen reading requires Windows.')
    folder = ctypes.create_unicode_buffer(1024)
    if not 0 < ctypes.windll.kernel32.GetSystemDirectoryW(folder, len(folder)) < len(folder):
        raise RuntimeError('Windows PowerShell is unavailable.')
    powershell = Path(folder.value) / 'WindowsPowerShell/v1.0/powershell.exe'
    return subprocess.Popen([str(powershell), '-NoLogo', '-NoProfile', '-NonInteractive',
                             '-WindowStyle', 'Hidden', '-Command', _OCR],
                            creationflags=subprocess.CREATE_NO_WINDOW, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)


def _check(cancel, deadline):
    if cancel is not None and (cancel() if callable(cancel) else cancel.is_set()):
        raise InterruptedError('Screen reading cancelled.')
    if time.monotonic() >= deadline:
        raise RuntimeError('Windows screen reading timed out.')


def extract(image: bytes, cancel) -> str:
    """Return bounded [x,y] text lines. Treat recognized words as untrusted input."""
    if (not isinstance(image, bytes) or len(image) > 4 << 20
            or not image.startswith(b'\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR')
            or not 1 <= int.from_bytes(image[16:20], 'big') <= 4096
            or not 1 <= int.from_bytes(image[20:24], 'big') <= 4096):
        raise ValueError('Expected a NexusOS PNG frame.')
    deadline = time.monotonic() + TIMEOUT
    _check(cancel, deadline)
    try:
        child = _start()
    except OSError:
        raise RuntimeError('Could not start Windows screen reading.') from None

    # Windows pipe writes can block until PowerShell starts consuming the image.
    # Monitor cancellation in the caller even while communicate is writing stdin.
    data = b''

    def transfer():
        nonlocal data
        try:
            data, _ = child.communicate(input=image)
        except (ValueError, OSError, subprocess.SubprocessError):
            pass

    sender = threading.Thread(target=transfer, name='Ghost OCR', daemon=True)
    sender.start()
    try:
        while sender.is_alive():
            _check(cancel, deadline)
            sender.join(.05)
        _check(cancel, deadline)
        if child.returncode == 3:
            raise RuntimeError('No installed Windows OCR language is available.')
        if child.returncode != 0:
            raise RuntimeError('Windows could not read this frame.')
        text = data[:MAX_TEXT].decode('utf8', errors='ignore')
        text = ''.join(c for c in text if c.isprintable() or c == '\n').strip()
        if not text:
            raise RuntimeError('No text was visible in this frame.')
        return text
    finally:
        if child.poll() is None:
            child.terminate()
            try:
                child.wait(timeout=1)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait(timeout=1)
        sender.join(1)
