"""Build a private Windows test kit from the verified lab inputs, never from a workspace."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import nexus_fork_card as card
import nexus_fork_package as package
import nexus_fork_runtime as runtime


TITLE = 'The last over'
LESSONS = [
    ('00:00', 'Add six balls', 'Change the dot ball to a four. Can you predict the new total?',
     '''runs = [1, 0, 4, 2, 1, 6]
print("This over:", sum(runs))
'''),
    ('06:20', 'Show a live score', 'Make the second ball a six and watch every later score change.',
     '''runs = [1, 0, 4, 2, 1, 6]
score = 0
for ball, run in enumerate(runs, 1):
    score += run
    print(f"Ball {ball}  |  +{run}  |  Score {score}")
'''),
    ('12:40', 'Win on the last ball', 'You need 15 runs. Change just ONE ball to win. Keep each ball between 0 and 6.',
     '''target = 15
runs = [1, 0, 4, 2, 1, 6]
score = 0

for ball, run in enumerate(runs, 1):
    score += run
    left = max(0, target - score)
    print(f"Ball {ball}  |  +{run}  |  Need {left} off {6-ball}")
    if score >= target:
        print("You win!")
        break
else:
    print("Try again. Change one ball and run the script.")
'''),
]


def samples(directory):
    directory.mkdir()
    blobs = []
    for at, heading, challenge, script in LESSONS:
        guide = (f'{heading}  /  {at}\n\n{challenge}\n\n'
                 '1. Open score.py in Notes and read the code.\n'
                 '2. Click Terminal, type python3 score.py and press Enter.\n'
                 '3. Edit score.py, save with Ctrl+S and run it again.\n\n'
                 'Shut down from the NexusOS menu to save a checkpoint on Windows.\n')
        blob = package.pack(TITLE, at, {'README.md': guide.encode(), 'score.py': script.encode()})
        package.write(directory / ('Cricket-' + at.replace(':', '') + '.nxfork'), blob)
        blobs.append(blob)
    (directory / 'The-last-over.html').write_bytes(card.render_course(blobs).encode())


def launcher(folder, filename, args):
    text = f'''@echo off
setlocal
cd /d "%~dp0" || exit /b 1
python -I -c "import sys, tkinter; sys.exit(sys.version_info < (3, 11))" >nul 2>&1
if errorlevel 1 (
  echo Nexus Fork needs Python 3.11 or later with Tk on this PC.
  pause
  exit /b 1
)
if not exist "C:\\Program Files\\qemu\\qemu-img.exe" goto missing
if not exist "C:\\Program Files\\qemu\\qemu-system-x86_64.exe" goto missing
python -I -B "arch\\x86_64\\nexus_fork.py" gui{args}
if errorlevel 1 pause
exit /b
:missing
echo Nexus Fork needs QEMU for Windows in C:\\Program Files\\qemu.
pause
exit /b 1
'''
    (folder / filename).write_bytes(text.replace('\n', '\r\n').encode('ascii'))


def assemble(folder, apt, desk, *, browser=False):
    # A closed list prevents stale disk images, secrets, working files or logs
    # from entering the archive. All desktop files are built in a fresh folder.
    if os.path.lexists(folder):
        raise FileExistsError('Choose a new output folder.')
    folder.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=folder.parent) as tmp:
        dest = Path(tmp) / 'kit'
        for item in ('build', 'nexus_fork', 'nexus_fork_package', 'nexus_fork_ui', 'nexus_fork_card', 'nexus_workspace',
                     'nexus_ghost', 'nexus_ghost_api', 'nexus_ghost_model', 'nexus_ghost_guide',
                     'nexus_ghost_consent', 'nexus_ghost_preview', 'nexus_ghost_ocr',
                     'nexus_ghost_live', 'nexus_ghost_live_ui', 'nexus_ghost_dictate',
                     'nexus_ghost_float', 'nexus_ghost_glass', 'nexus_ghost_surface'):
            path = dest / 'arch/x86_64' / (item + '.py')
            path.parent.mkdir(exist_ok=True, parents=True)
            shutil.copyfile(HERE / path.name, path)
        for name in ('arch/x86_64/nexus_ghost_glass.png', 'userland/fatput.py', 'tests/overlay_stage.py', 'tests/qmp_local.py', 'docs/NEXUS_FORK.md',
                     'docs/NEXUS_GHOST.md',
                     'docs/FORK_PILOT.md', 'LICENSE', 'arch/x86_64/uacpi/LICENSE', 'arch/x86_64/firmware/LICENSE.r8169'):
            path = dest / name
            path.parent.mkdir(exist_ok=True, parents=True)
            shutil.copyfile(ROOT / name, path)
        lab = dest / 'arch/x86_64/out/fork-runtime'
        runtime.build(lab, apt, desk, browser=browser)
        template = '1 GiB' if browser else '160 MiB'
        browser_hint = 'Try open Chrome in this offline desktop.\n' if browser else ''
        samples(dest / 'Lessons')
        launcher(dest, 'Start Nexus Fork.cmd', '')
        launcher(dest, 'Start Nexus Ghost.cmd', '')
        launcher(dest, 'Start Ghost with Groq.cmd', ' --groq')
        launcher(dest, 'Try Cricket Lab.cmd', ' "Lessons\\Cricket-1240.nxfork"')
        (dest / 'START HERE.txt').write_text(
            'Nexus Ghost   /   NexusOS Windows preview\n\n'
            'For Groq, extract the folder and open Start Ghost with Groq.cmd.\n'
            'Keep the suggested GPT-OSS 120B model. Qwen 3.8 27B handles screens.\n'
            'Enter your own key, choose Use API model, then Demo and Ghost Live.\n'
            'Click Control computer to type, or tap the mic and wait for Talk or type.\n'
            'Try open task manager. A complete request to open one built-in app runs directly.\n'
            f'{browser_hint}'
            'For an editable draft, check the words and press Enter to send.\n'
            'Drag the bar to move it. Right-click for options or use the three dots when typing.\n'
            'In the floating bar try calculator kholo, workspace 2 or Terminal kaha hai.\n'
            'Run can send your goal and up to five guest frames to your provider in 30s.\n'
            'Desktop navigation can run immediately. Review clicks, edits and model actions.\n'
            'Ctrl+Shift+J focuses the bar or stops a task while the shortcut is available.\n'
            'Keys stay in memory for this launcher session. Do not put them in a chat.\n\n'
            'For other options open Start Nexus Ghost.cmd.\n'
            'Choose Ghost settings > API key. Choose your provider and model, paste your key\n'
            'and select Test connection, then Use API model. For offline chat choose Local.\n'
            'Open Demo > Launch desktop, then press Ctrl+Shift+Space.\n'
            'Type notes kholo or select a project file and choose Ask Ghost > Include file.\n'
            'Ctrl+G starts Guide with your typed goal. Check each step carefully on Windows.\n'
            'Requests may cost money. Read docs\\NEXUS_GHOST.md.\n\n'
            'To try the Python lesson, open Try Cricket Lab.cmd.\n'
            'Read the files, choose Import lesson, then Launch desktop.\n'
            'In Terminal type python3 score.py and press Enter.\n'
            'Change one ball in Notes, press Ctrl+S and run it again.\n\n'
            'For other lessons use Start Nexus Fork.cmd. To preview all three chapters\n'
            'in a browser, open Lessons\\The-last-over.html. No upload or account needed.\n\n'
            'Requires Windows x64, Python 3.11+ with Tk and QEMU in C:\\Program Files\\qemu.\n'
            f'The first desktop needs a {template} template copy and 2 GiB of guest RAM.\n'
            'Use Shut Down inside NexusOS to finish. The Windows library is private to\n'
            'this Windows account and stored in %LOCALAPPDATA%\\NexusFork\\Library.\n'
            'The files are not encrypted. See docs\\NEXUS_FORK.md for details.\n'
            'Private test kit. No public distribution. See LICENSE and the included notices.\n',
            encoding='utf8')
        manifest = {}
        for p in sorted(dest.rglob('*')):
            if p.is_file():
                with p.open('rb') as f:
                    manifest[p.relative_to(dest).as_posix()] = hashlib.file_digest(f, 'sha256').hexdigest()
        (dest / 'SHA256.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf8')
        dest.rename(folder)
    print('Created', folder, 'with', len(manifest), 'verified inputs and outputs.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dest', type=Path)
    parser.add_argument('--apt-cache', type=Path, required=True)
    parser.add_argument('--desk-cache', type=Path)
    parser.add_argument('--with-chrome', action='store_true', help='Use local Chrome archives in a private test kit.')
    args = parser.parse_args()
    assemble(args.dest, args.apt_cache, args.desk_cache, browser=args.with_chrome)
