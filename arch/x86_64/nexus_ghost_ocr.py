"""Local Windows OCR for approved NexusOS frames. No files or network."""
import ctypes
from pathlib import Path
import subprocess
import sys
import threading
import time


TIMEOUT = 12
MAX_TEXT = 7600

# Constant PowerShell source. Both pipes use a little-endian Int32 byte count before each payload.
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
function Read-Frame([int]$length) {
    $png = $reader.ReadBytes($length)
    if ($png.Length -ne $length) { exit 1 }
    $memory = [System.IO.MemoryStream]::new($png, $false)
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
    $bitmap.Dispose()
    $stream.Dispose()
    $memory.Dispose()
    $count = [Math]::Min($data.Length, 7600)
    $writer.Write([int]$count)
    $writer.Write($data, 0, $count)
    $writer.Flush()
}
$reader = [System.IO.BinaryReader]::new([Console]::OpenStandardInput())
$writer = [System.IO.BinaryWriter]::new([Console]::OpenStandardOutput())
while ($true) {
    try { $length = $reader.ReadInt32() } catch [System.IO.EndOfStreamException] { break }
    if ($length -lt 24 -or $length -gt 4194304) { exit 1 }
    Read-Frame $length
}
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


def _validate(image):
    if (not isinstance(image, bytes) or not 24 <= len(image) <= 4 << 20
            or not image.startswith(b'\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR')
            or not 1 <= int.from_bytes(image[16:20], 'big') <= 4096
            or not 1 <= int.from_bytes(image[20:24], 'big') <= 4096):
        raise ValueError('Expected a NexusOS PNG frame.')


def _exchange(child, image):
    # Popen's buffered streams read exactly the requested size unless at EOF.
    child.stdin.write(len(image).to_bytes(4, 'little'))
    child.stdin.write(image)
    child.stdin.flush()
    header = child.stdout.read(4)
    size = int.from_bytes(header, 'little')
    if len(header) != 4 or size > MAX_TEXT:
        raise ValueError()
    data = child.stdout.read(size)
    if len(data) != size:
        raise ValueError()
    return data


class LiveOCR:
    """Reuse one hidden Windows OCR engine during a short session. Close in finally."""

    def __init__(self):
        self._child = None
        self._lock = threading.Lock()
        self._closed = threading.Event()

    def _ensure_worker(self):
        if self._closed.is_set():
            raise InterruptedError('Screen reading cancelled.')
        if self._child is None:
            try:
                self._child = _start()
            except OSError:
                raise RuntimeError('Could not start Windows screen reading.') from None
        return self._child

    def warmup(self):
        """Let Windows load the OCR engine in advance, without sending a frame."""
        with self._lock:
            self._ensure_worker()

    def _stop(self):
        child, self._child = self._child, None
        if child is None:
            return
        if child.poll() is None:
            child.terminate()
        try:
            child.wait(timeout=1)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait(timeout=1)
        for pipe in (child.stdin, child.stdout):
            try:
                pipe.close()
            except OSError:
                pass  # Windows can report a broken pipe while flushing a cancelled write.

    def close(self):
        self._closed.set()
        with self._lock:
            self._stop()

    def extract(self, image: bytes, cancel) -> str:
        """Return bounded [x,y] text lines. Treat recognized words as untrusted input."""
        deadline = time.monotonic() + TIMEOUT
        sender = data = None

        # Either pipe may block. Monitor cancellation on the caller's thread.
        def transfer(child):
            nonlocal data
            try:
                data = _exchange(child, image)
            except (ValueError, OSError, subprocess.SubprocessError):
                pass  # Missing data becomes a generic read error below.

        with self._lock:
            try:
                _validate(image)
                _check(cancel, deadline)
                child = self._ensure_worker()
                sender = threading.Thread(target=transfer, args=(child,), name='Ghost OCR', daemon=True)
                sender.start()
                while True:
                    _check(cancel, deadline)
                    if self._closed.is_set():
                        raise InterruptedError('Screen reading cancelled.')
                    if not sender.is_alive():
                        break
                    sender.join(.05)
                status = child.poll()
                if status == 3:
                    raise RuntimeError('No installed Windows OCR language is available.')
                if data is None or status is not None:
                    raise RuntimeError('Windows could not read this frame.')
                text = data.decode('utf8', errors='ignore')
                text = ''.join(c for c in text if c.isprintable() or c == '\n').strip()
                if not text:
                    raise RuntimeError('No text was visible in this frame.')
                return text
            except BaseException:
                # A partially written request or response cannot be safely retried on this pipe.
                self._stop()
                if sender is not None and sender.is_alive():
                    sender.join(1)
                raise


def extract(image: bytes, cancel) -> str:
    """Read one frame and release the engine immediately."""
    reader = LiveOCR()
    try:
        return reader.extract(image, cancel)
    finally:
        reader.close()
