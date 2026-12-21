"""Package a trusted test directory inside NexusOS and verify the Docker save archive."""
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parents[1] / 'arch/x86_64'
sys.path.insert(0, str(HERE))
import nexus_rootfs
sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_aurora_rootfs


def check(work):
    project = work / 'demo'
    (project / 'docs').mkdir(parents=True)
    (project / 'docs' / 'info.txt').write_bytes(b'Hello from NexusOS')
    (project / 'demo.sh').write_bytes(b'/bin/busybox cat /workspace/docs/info.txt')
    (project / '.hidden').write_bytes(b'excluded')
    (project / 'test.key').write_bytes(b'excluded')
    archive = work / 'demo.tar'
    cmd = [sys.executable, '-I', HERE / 'build.py', 'containers', '--native',
           '--project', project, '--save', archive]
    subprocess.run(cmd, check=True, timeout=360)
    tree = nexus_rootfs.flatten(archive)
    assert set(tree) == {'bin/busybox', 'workspace/docs/info.txt', 'workspace/demo.sh'}
    assert tree['workspace/docs/info.txt'] == b'Hello from NexusOS'
    assert tree['workspace/demo.sh'] == (project / 'demo.sh').read_bytes()
    assert tree['bin/busybox'].startswith(b'\x7fELF')
    test_aurora_rootfs.main(demo=tree)
    before = hashlib.sha256(archive.read_bytes()).digest()
    retry = subprocess.run(cmd, capture_output=True, timeout=20)
    assert retry.returncode and b'Choose a new output file' in retry.stderr
    assert hashlib.sha256(archive.read_bytes()).digest() == before
    print('PASS native Docker project packaging, filtered files and overwrite protection')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='nexus-package-') as folder:
        check(Path(folder))
