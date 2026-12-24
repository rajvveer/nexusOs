"""Aurora Notes, the real application without a display, on two disposable offline images (tests/aurora_notes_test.c)."""
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import aurora_guest


def main():
    with tempfile.TemporaryDirectory(prefix='nexus-notes-') as tmp:
        work = Path(tmp)
        binary = work / 'notes.elf'
        aurora_guest.build(aurora_guest.ROOT / 'tests/aurora_notes_test.c', binary)
        for kind in ('fat', 'ext4'):
            aurora_guest.boot(work, kind, [(binary, 'sbin/init'), *aurora_guest.runtime('libxkbcommon.so.0')],
                              'AURORA NOTES TEST PASSED')
            print(f'{kind} Aurora Notes passed')


if __name__ == '__main__':
    main()
