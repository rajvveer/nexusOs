"""Administrator account for the Aurora network tests' disposable FAT32 overlays."""
from sha512_crypt import sha512_crypt

PASSWORD = 'networkAdmin7'
WINDOW = 'AURORA WINDOW app=nexus.authenticate'
APPROVED = 'POLKIT CHECK uid=1000 action=org.nexus.network.configure peer=1000 -> AUTHORIZED'


def files():
    """Skip the greeter while requiring real administrator authentication for network changes."""
    return {
        'etc/passwd': b'root:x:0:0:root:/root:/bin/bash\nnexus:x:1000:1000:nexus:/home/nexus:/bin/bash\n',
        'etc/group': b'root:x:0:\ntty:x:5:\nsudo:x:27:nexus\nnexus:x:1000:\n',
        'etc/shadow': ('root:!:20000:0:99999:7:::\nnexus:%s:20000:0:99999:7:::\n' % sha512_crypt(PASSWORD, 'NetTestSalt12345')).encode(),
        'home/nexus/.aurora/login.conf': b'autologin=1\nlock_after=0\nlock_on_sleep=1\n',
    }
