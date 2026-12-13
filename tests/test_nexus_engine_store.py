"""Two offline Docker Engine boots using only a fresh ext4 volume."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'arch/x86_64'))
import build
import nexus_engine as engine


def verify(work):
    os.environ['NEXUS_DATA'] = str(work)
    kernel, initrd = engine.image(work, verify=True, persistent=True)
    for phase in ('CREATED', 'RESTORED'):
        cmd = [build.QEMU, *build.desktop_cpu_options(), '-m', '3072', '-smp', '2',
               '-kernel', kernel, '-initrd', initrd, '-append', 'console=ttyS0 quiet panic=1 random.trust_cpu=on',
               '-nic', 'none', '-display', 'none', '-monitor', 'none', '-serial', 'stdio', '-no-reboot',
               *engine.store_drive('test')]
        result = subprocess.run(cmd, capture_output=True, timeout=150)
        log = (result.stdout + result.stderr).decode(errors='replace')
        for marker in ['NEXUS_STORE_MOUNTED', 'NEXUS_VOLUME_' + phase, 'NEXUS_DOCKER_PASS', 'NEXUS_STORE_CLOSED']:
            if result.returncode or marker not in log:
                raise AssertionError(marker + '\n' + log[-3000:])
            print('PASS', marker)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='nexus-docker-test-') as tmp:
        verify(Path(tmp))
