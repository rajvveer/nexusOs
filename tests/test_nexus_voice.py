"""Windows host, disposable offline x86-64 QEMU guest, synthetic speech only."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile
import wave

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'arch/x86_64'), str(ROOT / 'userland')]
import nexus_voice
import ext4lib

OUT = Path(os.environ.get('NEXUS_VOICE_TEST_OUT', ROOT / 'arch/x86_64/out'))
RUNTIME = OUT / 'chrome-root/usr/lib/x86_64-linux-gnu'


def speech(work):
    # 18 = SAPI SAFT16kHz16BitMono, 3 = SSFMCreateForWrite.
    script = r"""
$ErrorActionPreference='Stop'
$voice=New-Object -ComObject SAPI.SpVoice
$voices=$voice.GetVoices('Language=409')
if (!$voices.Count) { throw 'Install a US English desktop voice for the test' }
$voice.Voice=$voices.Item(0)
foreach ($token in $voices) { if ($token.GetDescription() -match "Zira") { $voice.Voice=$token; break } }
foreach ($clip in @(@('open','Open calculator.'),@('math','What is seven times six?'))) {
    $stream=New-Object -ComObject SAPI.SpFileStream
    $stream.Format.Type=18
    $stream.Open([IO.Path]::Combine($env:NEXUS_TEST_AUDIO,$clip[0]+'.wav'),3,$false)
    try { $voice.AudioOutputStream=$stream; $null=$voice.Speak($clip[1],0) }
    finally { $stream.Close() }
}
"""
    subprocess.run(['powershell.exe', '-NoProfile', '-NonInteractive', '-Command', script],
                   env=dict(os.environ, NEXUS_TEST_AUDIO=str(work)), check=True, timeout=30)
    # Duplicate each sample across channels and three input frames to
    # reproduce the 16 kHz utterance after conversion from 48 kHz stereo.
    with wave.open(str(work / 'open.wav'), 'rb') as clip:
        assert (clip.getframerate(), clip.getnchannels(), clip.getsampwidth()) == (16000, 1, 2)
        speech_data = clip.readframes(clip.getnframes())
    with wave.open(str(work / 'stereo.wav'), 'wb') as wav:
        wav.setparams((2, 2, 48000, 0, 'NONE', ''))
        wav.writeframes(b''.join(speech_data[i:i+2] * 6 for i in range(0, len(speech_data), 2)))
    with wave.open(str(work / 'silent.wav'), 'wb') as wav:
        wav.setparams((1, 2, 16000, 0, 'NONE', ''))
        wav.writeframes(bytes(32000))
    (work / 'broken.wav').write_bytes((work / 'open.wav').read_bytes()[:80])


def verify(work):
    speech(work)
    files = nexus_voice.files()
    nexus_voice.build(work / 'init', ROOT / 'tests/voice_guest.c')
    files['sbin/init'] = work / 'init'
    files['lib64/ld-linux-x86-64.so.2'] = RUNTIME / 'ld-linux-x86-64.so.2'
    for name in ('libc.so.6', 'libm.so.6'):
        files['lib/x86_64-linux-gnu/' + name] = RUNTIME / name
    files['guide.txt'] = work / 'guide.txt'
    files['guide.txt'].write_text("Notes saves plain text.\nOpen Calculator to add prices.\n"
                                  "Files manages archives.\nCalendar shows dates.\n", encoding='ascii')
    for clip in work.glob('*.wav'):
        files[clip.name] = clip
    disk = work / 'test.img'
    ext4lib.mkfs(str(disk), size_bytes=96 << 20)
    fs = ext4lib.Writer(str(disk))
    try:
        for dest, src in files.items():
            fs.put_file(str(src), '/' + dest, mode=0o755)
        fs.ensure_dir(['tmp'], mode=0o1777)
    finally:
        fs.close()
    kernel = work / 'kernel.img'
    shutil.copyfile(OUT / 'nexus64.img', kernel)
    log = work / 'serial.log'
    qemu = shutil.which('qemu-system-x86_64') or r'C:\Program Files\qemu\qemu-system-x86_64.exe'
    proc = subprocess.run([qemu, '-cpu', 'max', '-m', '512', '-net', 'none',
                           '-drive', f'file={kernel},format=raw,if=floppy,readonly=on',
                           '-drive', f'file={disk},format=raw,if=ide', '-boot', 'a', '-display', 'none',
                           '-vga', 'none', '-device', 'virtio-vga', '-serial', f'file:{log}',
                           '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4'], timeout=120)
    out = log.read_text(errors='replace')
    if (proc.returncode != 33 or 'Line 2: Open Calculator to add prices.' not in out
            or 'Nexus> ' not in out or out.count('Line 3: Files manages archives.') < 2
            or 'NEXUS VOICE TEST PASSED' not in out or 'INIT SESSION RETURNED' not in out
            or 'KERNEL_FAULT' in out or 'USER_FAULT' in out):
        raise AssertionError(out[-4000:])
    print(out[out.index('NEXUS VOICE START'):out.index('NEXUS VOICE TEST PASSED') + 23])


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='nexus-voice-') as directory:
        verify(Path(directory))
