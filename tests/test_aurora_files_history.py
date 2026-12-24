"""Aurora Files, the real application without a display, on two disposable offline images: navigation, search, copy, move,
rename, undo, drag and drop, the Trash, what a double click starts and Compress (tests/aurora_files_history_test.c).
Requires the x64 boot image and unpacked glibc runtime under arch/x86_64/out.
"""
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import aurora_guest


def main():
    with tempfile.TemporaryDirectory(prefix='aurora-files-') as tmp:
        work = Path(tmp)
        binary = work / 'files.elf'
        aurora_guest.build(aurora_guest.ROOT / 'tests/aurora_files_history_test.c', binary)
        for kind in ('fat', 'ext4'):
            aurora_guest.boot(work, kind, [(binary, 'sbin/init'), *aurora_guest.runtime('libxkbcommon.so.0')],
                              'AURORA FILE HISTORY PASSED')
            print(f'{kind} Aurora Files passed')


if __name__ == '__main__':
    main()
