"""Secure Boot covers the kernel command line (wave 3, boot3 M3): under firmware Secure Boot only kernel.bin's built-in
line (signed with the kernel) is trusted as a whole; the unsigned sources (\\EFI\\NEXUS\\CMDLINE.TXT, EFI LoadOptions) pass
only arch/x86_64/uefi/cmdline_policy.h's allowlist, refused options are logged by the loader and the kernel.

python -I tests/test_x64_sb_cmdline.py [WORKDIR] [--only a,b]      (needs the Secure Boot keys, see uefi/secureboot.py)

Cases:
  policy         host build of cmdline_policy.h: hostile options refused (lockdown=none|integrity, nosmap, nokaslr,
                 kaslr.slide=, init=, roothash=, nexus.slot= from CMDLINE.TXT, nexus.secureboot=0, kguard.probe, test and
                 trace hooks, nexus.install.yes, prefix tricks like rootx= / root without a value, control bytes),
                 install/keyboard/display/diagnostic options allowed, the A/B options only from chained LoadOptions
  hostile_esp    OVMF secure build, NexusOS keys enrolled, signed loader + KERNEL.SIG; CMDLINE.TXT mixes hostile and
                 allowed options: the loader refuses each hostile one (console/COM1), the kernel reports
                 cmdline=signed+allowlist and lists them, keeps integrity lockdown, SMAP, KASLR; the allowed ones arrive
  loadoptions    a UEFI boot entry (Boot0000 in the enrolled variable store: the loader at EFI/NEXUS/LOADER.EFI with
                 hostile OptionalData = EFI LoadOptions; no EFI/BOOT/BOOTX64.EFI on the ESP): refused the same way
  signed_builtin kernel.bin's built-in line "nokaslr sbxtrace" (not in the allowlist), signed: honoured under Secure Boot
                 (KASLR off), while the same words from CMDLINE.TXT were refused (hostile_esp)
  tampered       the built-in line changed after signing: the loader's signature check refuses the kernel
  sb_off         the hostile CMDLINE.TXT without Secure Boot: no policy, every option reaches the kernel (nosmap -> SMAP off)
"""
import importlib.util
import re
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HERE = ROOT / 'arch/x86_64'
OUT = HERE / 'out'
QEMU = r'C:\Program Files\qemu\qemu-system-x86_64.exe'
SHARE = Path(r'C:\Program Files\qemu\share')
args = [a for a in sys.argv[1:] if not a.startswith('--')]
WORK = Path(args[0]) if args else OUT / 'sb-cmdline-test'
ONLY = set(sys.argv[sys.argv.index('--only') + 1].split(',')) if '--only' in sys.argv else None
WORK.mkdir(parents=True, exist_ok=True)


def mod(name, p):
    s = importlib.util.spec_from_file_location(name, p); m = importlib.util.module_from_spec(s); s.loader.exec_module(m); return m


sb = mod('sbc_sb', HERE / 'uefi/secureboot.py')
sbefi = mod('sbc_sbefi', HERE / 'uefi/secureboot_efi.py')
mkuefi = mod('sbc_mkuefi', ROOT / 'mkuefi.py')
zimage = mod('sbc_zimage', HERE / 'zimage.py')
build = mod('sbc_build', HERE / 'build.py')
if not (sb.DEFAULT_KEYDIR / 'kernel_private.pem').exists():
    raise SystemExit(f'no keys in {sb.DEFAULT_KEYDIR}; run `python -I arch/x86_64/uefi/secureboot.py gen` first')
HOSTILE = ['lockdown=none', 'nosmap', 'nokaslr', 'kaslr.slide=0x200000', 'init=/bin/sh', 'roothash=00ff', 'nexus.slot=b',
           'nexus.secureboot=0', 'kguard.probe', 'sbxtrace', 'nexus.install.yes', 'mm.audit', 'rootx=1', 'vcam']
ALLOWED = ['rootwait', 'vconsole.keymap=de', 'video=1920x1080', 'noresume', 'lockdown=confidentiality']
results = []


def case(name):
    def wrap(function):
        if ONLY and name not in ONLY: return
        start = time.monotonic(); function(); results.append(name)
        print(f'PASS {name} ({time.monotonic() - start:.1f}s)', flush=True)
    return wrap


@case('policy')
def _():
    exe = WORK / 'sb_cmdline_test.exe'
    subprocess.run([str(build.compiler()), 'cc', '-target', 'x86_64-windows-gnu', '-O2', '-Wall', '-Wextra', '-Werror',
                    str(ROOT / 'tests/sb_cmdline_test.c'), '-o', str(exe)], check=True)
    refuse = HOSTILE + ['lockdown=integrity', 'root', 'root=', 'nexus.chained=1', 'nexus.rollback=a', 'test.fd-release-sleep',
                        'pm.test-nvs=1', 'noaesni', 'nexus.install.any-source', 'md_mod.start_dirty_degraded=1', 'kmsg.trace',
                        'vpad', 'rootwaitx', 'xrootwait', 'diag\x01', 'video', 'acpi.testfail', 'selftest.poweroff', 'x' * 300]
    allow = ALLOWED + ['root=PARTUUID=4b687d6b-0273-474b-9d05-5a9ae46b80f6', 'nexus.install=nvme0n1', 'nexus.install.encrypt',
                       'cryptroot=PARTUUID=1', 'rd.luks.uuid=abc', 'resume=PARTUUID=2', 'resume_offset=8', 'diag', 'noioapic',
                       'acpi_osi=!', 'rd.lvm.vg=vg0', 'quiet']
    def verdict(source, options):
        return subprocess.run([str(exe), source, *options], capture_output=True, text=True, check=True).stdout.split()
    got = verdict('file', refuse); assert got == ['refuse'] * len(refuse), list(zip(refuse, got))
    got = verdict('file', allow); assert got == ['allow'] * len(allow), list(zip(allow, got))
    chained = ['nexus.chained=1', 'nexus.slot=b', 'nexus.trial=0123', 'nexus.try=2', 'nexus.rollback=a']
    assert verdict('loadoptions', chained) == ['allow'] * 5 and verdict('file', chained) == ['refuse'] * 5
    unchained = [o for o in HOSTILE if not o.startswith('nexus.slot=')]   # nexus.slot= passes only chained LoadOptions
    assert verdict('loadoptions', unchained) == ['refuse'] * len(unchained)
    exe.unlink()


SIG = WORK / 'kernel.sig'
CODE = WORK / 'secure-code.fd'
LOADER = WORK / 'BOOTX64-signed.EFI'


def prepare():
    if not CODE.exists(): shutil.copyfile(SHARE / 'edk2-x86_64-secure-code.fd', CODE)
    if not LOADER.exists():
        sbefi.sign_pe(str(OUT / 'BOOTX64.EFI'), str(LOADER)); sbefi.verify_pe(LOADER, HERE / 'uefi/keys/db.der')


def esp_image(tag, kernel, signature, cmdline='', loader_path='EFI/BOOT/BOOTX64.EFI', startup=None):
    volume = mkuefi.Fat(131072 - 34 - 2048 + 1, True, 'NEXUS ESP', hidden=2048)
    volume.put(loader_path, LOADER.read_bytes()); volume.put('EFI/NEXUS/KERNEL.BIN', kernel)
    if signature is not None: volume.put('EFI/NEXUS/KERNEL.SIG', signature)
    if cmdline: volume.put('EFI/NEXUS/CMDLINE.TXT', cmdline.encode('ascii') + b'\n')
    volume.put('STARTUP.NSH', (startup or '\\' + loader_path.replace('/', '\\')).encode('ascii') + b'\r\n')
    image = WORK / (tag + '.img'); image.write_bytes(mkuefi.gpt_disk(volume.finish(), 131072))
    return image


def boot_entry(vars_fd, loader_path, options):
    """Append Boot0000 (the ESP's loader_path, OptionalData = options as UCS-2) and BootOrder to an enrolled store."""
    data = bytearray(vars_fd.read_bytes())
    start = data.find(sbefi.AUTH_VARSTORE_GUID) + 28
    end = start
    while struct.unpack_from('<H', data, end)[0] == 0x55AA:   # walk the variables enroll_varstore wrote
        name_size, data_size = struct.unpack_from('<II', data, end + 36)
        end += (60 + name_size + data_size + 3) & ~3
    total = 131072; first, last = 2048, total - 34   # esp_image(): mkuefi.gpt_disk(..., 131072)
    harddrive = struct.pack('<BBHIQQ16sBB', 4, 1, 42, 1, first, last - first + 1, mkuefi.uuid.uuid5(mkuefi.NAMESPACE, 'esp').bytes_le, 2, 2)
    path = ('\\' + loader_path.replace('/', '\\')).encode('utf-16-le') + bytes(2)
    filepath = struct.pack('<BBH', 4, 4, 4 + len(path)) + path
    device_path = harddrive + filepath + struct.pack('<BBH', 0x7F, 0xFF, 4)
    option = struct.pack('<IH', 1, len(device_path)) + 'NexusOS test'.encode('utf-16-le') + bytes(2) + device_path + options.encode('utf-16-le') + bytes(2)
    entries = sbefi.var_entry('Boot0000', sbefi.EFI_GLOBAL_VARIABLE, option, 0x7) + sbefi.var_entry('BootOrder', sbefi.EFI_GLOBAL_VARIABLE, bytes(2), 0x7)
    assert all(b == 0xFF for b in data[end:end + len(entries) + 64]), 'no room after the enrolled variables'
    data[end:end + len(entries)] = entries
    vars_fd.write_bytes(bytes(data))


def boot(tag, esp, secure=True, until=None, timeout=180, entry=None):
    serial = WORK / (tag + '.log'); serial.unlink(missing_ok=True)
    vars_fd = WORK / (tag + '-vars.fd')
    if secure:
        sbefi.enroll_varstore(str(SHARE / 'edk2-i386-vars.fd'), str(vars_fd))
        if entry: boot_entry(vars_fd, *entry)
        firmware = ['-machine', 'q35,smm=on', '-global', 'driver=cfi.pflash01,property=secure,value=on', '-global', 'ICH9-LPC.disable_s3=1',
                    '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={CODE}', '-drive', f'if=pflash,format=raw,unit=1,file={vars_fd}']
    else:
        firmware = ['-machine', 'q35', '-bios', str(build.ovmf_unified())]
    cmd = [QEMU, *firmware, '-cpu', 'max', '-m', '256', '-smp', '2',
           '-drive', f'if=none,id=esp,format=raw,snapshot=on,file={esp}', '-device', 'ide-hd,drive=esp,bus=ide.2' + ('' if entry else ',bootindex=0'),
           '-display', 'none', '-vga', 'none', '-device', 'virtio-vga', '-serial', f'file:{serial}', '-no-reboot',
           '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
    start = time.monotonic()
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    while time.monotonic() - start < timeout and p.poll() is None:
        if until and serial.exists() and until in serial.read_text(errors='replace'): time.sleep(1); break
        time.sleep(0.2)
    if p.poll() is None: p.kill()
    p.wait()
    esp.unlink(missing_ok=True); vars_fd.unlink(missing_ok=True)
    log = serial.read_text(errors='replace')
    print(f'  {tag}: exit {p.returncode} after {time.monotonic() - start:.1f}s', flush=True)
    return p.returncode, log


def kernel_cmdline(log):
    m = re.search(r'\[64\] BOOT source=UEFI.*?(?: cmdline="([^"]*)")?\n', log)
    assert m, log[-3000:]
    return (m.group(1) or '').split()


def check_filtered(tag, log, source):
    assert 'Firmware Secure Boot: active' in log and '[64] SECUREBOOT firmware=on kernel_verified=yes cmdline=signed+allowlist' in log, log[-3000:]
    for option in HOSTILE:
        assert f'Secure Boot: refused unsigned kernel option {option} ({source})' in log, (tag, option, log[-4000:])
    line = re.search(r'\[64\] SECUREBOOT refused unsigned kernel options: (.*)', log)
    assert line and line.group(1).split() == HOSTILE, (tag, line and line.group(1))
    words = kernel_cmdline(log)
    assert not set(words) & set(HOSTILE), (tag, words)
    for option in ALLOWED: assert option in words, (tag, option, words)
    assert '[64] Lockdown: confidentiality' in log, 'lockdown=confidentiality (allowed: raises the level) missing'
    assert 'SMAP=on' in log and re.search(r'\[64\] KASLR on slide=', log), (tag, 'SMAP/KASLR must stay on')
    assert '[64] ALL TESTS PASSED' in log, log[-3000:]


@case('hostile_esp')
def _():
    prepare(); sb.sign(OUT / 'kernel.bin', SIG, sb.DEFAULT_KEYDIR)
    esp = esp_image('hostile_esp', (OUT / 'kernel.bin').read_bytes(), SIG.read_bytes(), ' '.join(HOSTILE[:7] + ALLOWED + HOSTILE[7:]))
    rc, log = boot('hostile_esp', esp)
    assert rc == 33, (rc, log[-3000:])
    check_filtered('hostile_esp', log, 'CMDLINE.TXT')


@case('loadoptions')
def _():
    prepare(); sb.sign(OUT / 'kernel.bin', SIG, sb.DEFAULT_KEYDIR)
    # the boot manager starts Boot0000 = EFI/NEXUS/LOADER.EFI with the hostile options as its OptionalData (no
    # EFI/BOOT/BOOTX64.EFI on the ESP; the secure OVMF build has no shell to run STARTUP.NSH)
    options = ' '.join(HOSTILE[:7] + ALLOWED + HOSTILE[7:])
    esp = esp_image('loadoptions', (OUT / 'kernel.bin').read_bytes(), SIG.read_bytes(), loader_path='EFI/NEXUS/LOADER.EFI')
    rc, log = boot('loadoptions', esp, timeout=240, entry=('EFI/NEXUS/LOADER.EFI', options))
    if 'NexusOS UEFI loader' not in log:
        raise AssertionError('the firmware did not start Boot0000: ' + log[-2000:])
    assert rc == 33, (rc, log[-3000:])
    check_filtered('loadoptions', log, 'LoadOptions')


@case('signed_builtin')
def _():
    prepare()
    kernel = zimage.set_cmdline((OUT / 'kernel.bin').read_bytes(), 'nokaslr sbxtrace')
    staged = WORK / 'builtin-kernel.bin'; staged.write_bytes(kernel); sb.sign(staged, SIG, sb.DEFAULT_KEYDIR)
    esp = esp_image('signed_builtin', kernel, SIG.read_bytes(), 'rootwait nosmap')
    rc, log = boot('signed_builtin', esp)
    assert rc == 33 and '[64] ALL TESTS PASSED' in log, (rc, log[-3000:])
    assert 'Built-in command line: nokaslr sbxtrace' in log and '[64] KASLR off (nokaslr)' in log, log[-3000:]
    words = kernel_cmdline(log)
    assert words[:2] == ['nokaslr', 'sbxtrace'] and 'rootwait' in words and 'nosmap' not in words and 'SMAP=on' in log, words
    staged.unlink()


@case('tampered')
def _():
    prepare()
    kernel = zimage.set_cmdline((OUT / 'kernel.bin').read_bytes(), 'nokaslr')
    staged = WORK / 'builtin-kernel.bin'; staged.write_bytes(kernel); sb.sign(staged, SIG, sb.DEFAULT_KEYDIR); staged.unlink()
    tampered = zimage.set_cmdline(kernel, 'nosmap lockdown=none')   # what someone with ESP access would like to run
    esp = esp_image('tampered', tampered, SIG.read_bytes())
    rc, log = boot('tampered', esp, until='signature verification FAILED', timeout=120)
    assert 'KERNEL.BIN signature verification FAILED' in log and 'NexusOS native x86-64' not in log, log[-3000:]


@case('sb_off')
def _():
    prepare()
    esp = esp_image('sb_off', (OUT / 'kernel.bin').read_bytes(), None, ' '.join(['nosmap', 'kguard.probe'] + ALLOWED))
    rc, log = boot('sb_off', esp, secure=False)
    assert rc == 33 and 'Firmware Secure Boot: inactive' in log and 'refused unsigned' not in log, (rc, log[-3000:])
    words = kernel_cmdline(log)
    assert 'nosmap' in words and 'kguard.probe' in words and ('SMAP=present-off' in log or 'SMAP=absent' in log), (words, log[-2000:])


for p in (SIG, CODE, LOADER): p.unlink(missing_ok=True)
print(f'PASS Secure Boot command line: {len(results)} cases ({", ".join(results)})')
