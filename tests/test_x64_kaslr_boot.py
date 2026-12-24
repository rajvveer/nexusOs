"""KASLR boot-time slide: chosen by the loaders (BIOS stub zboot.c, UEFI BOOTX64.EFI), applied to every relocation site,
mapped by start32 (entry.asm boot_kpd), honoured by virt_to_phys/kallsyms/hibernation/the crash path. Run after
`arch/x86_64/build.py build`.

python -I tests/test_x64_kaslr_boot.py [work dir] [--quick] [--whpx] [--only a,b]

Host cases (no VM):
  table      kernel.bin's relocation table == the in-image absolute relocations of kernel-relocs.elf (kaslr.py); the C
             applier (kaslr_boot.h, host build) produces exactly zimage.slid() for several slides; the slid image differs
             from the linked one only at table sites; hostile tables (truncated, out of range, malformed ULEB128,
             wrong counts) are refused before anything is written
  identity   kaslr_info.build_sha256 = SHA-256 of the unrelocated text + rodata (the hibernation identity of every slide)
  choose     kaslr_choose(): nokaslr, kaslr.slide= (valid, unaligned, too large, garbage), random values spread over all
             509 slots and stay 2 MiB aligned below 1016 MiB
VM cases (TCG unless --whpx; every boot runs the kernel's self-tests to "[64] ALL TESTS PASSED"):
  bios_forced   BIOS floppy with kaslr.slide= 0x200000, the largest slide 0x3F600000 and nokaslr: the kernel reports
                exactly that slide, its text at 0xFFFFFFFF80100000 + slide; an invalid kaslr.slide= is refused by the stub
  bios_random   6 default BIOS boots: random slides (several distinct, aligned, in range), entropy rdrand+tsc
  weak          a CPU without RDRAND/RDSEED (qemu64,-rdrand): the slide is still random, reported WEAK (TSC only)
  uefi          UEFI: two random boots, the largest slide, nokaslr; the loader reports KASLR, entropy includes efi-rng
                when a virtio-rng device backs EFI_RNG_PROTOCOL
  smp           4 CPUs at the largest slide on BIOS and UEFI (AP trampoline, per-CPU stubs)
  kallsyms      the apps disk's kptr campaign at slide 0x2A400000: /proc/kallsyms reveals native_dispatch at its
                kernel.elf address + slide; every disk campaign passes at that slide
  symbolize     the kguard campaign (contained kernel faults) at slide 0x13600000: ksymbolize.py maps each KERNEL_FAULT
                rip, minus the slide, into kernel.elf's text
  whpx          (--whpx) random + largest-slide BIOS and UEFI boots under WHPX with 4 CPUs
Hibernation across different slides is covered by tests/test_x64_suspend.py --only hibernate (every boot draws its own
slide; the resuming kernel jumps into the image's layout).
"""
from pathlib import Path
import hashlib
import importlib.util
import random
import re
import shutil
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
HERE = ROOT / 'arch/x86_64'
OUT = HERE / 'out'
QEMU = Path(r'C:\Program Files\qemu\qemu-system-x86_64.exe')
args = [a for a in sys.argv[1:] if not a.startswith('--')]
WORK = Path(args[0]) if args else OUT / 'kaslr-boot-test'
QUICK = '--quick' in sys.argv
WHPX = '--whpx' in sys.argv
ONLY = set(sys.argv[sys.argv.index('--only') + 1].split(',')) if '--only' in sys.argv else None
WORK.mkdir(parents=True, exist_ok=True)
MAX_SLIDE = 0x40000000 - 0x800000          # NEXUS_KASLR_RANGE - NEXUS_KERNEL_LIMIT
SLOTS = MAX_SLIDE // 0x200000 + 1


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec); spec.loader.exec_module(value); return value


build = module('kb_build', HERE / 'build.py')
zimage = module('kb_zimage', HERE / 'zimage.py')
kaslr = module('kb_kaslr', HERE / 'uefi/kaslr.py')
ksym = module('kb_ksym', HERE / 'ksymbolize.py')
kernel = (OUT / 'kernel.bin').read_bytes()
flat = zimage.unpack(kernel)
_, HEADER = zimage.find_header(kernel)
results = []


def case(name):
    def wrap(function):
        if ONLY and name not in ONLY: return
        start = time.monotonic()
        function()
        results.append(name)
        print(f'PASS {name} ({time.monotonic() - start:.1f}s)', flush=True)
    return wrap


def host_tool():
    exe = WORK / 'kaslr_boot_test.exe'
    if not exe.exists():
        subprocess.run([str(build.compiler()), 'cc', '-target', 'x86_64-windows-gnu', '-O2', '-DNEXUS_HOSTED', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=undefined', '-fsanitize-trap=undefined', str(ROOT / 'tests/kaslr_boot_test.c'), '-o', str(exe)], check=True)
    return exe


def elf_symbol(name):
    for value, _, symbol in ksym.symbols(OUT / 'kernel.elf'):
        if symbol == name: return value
    raise KeyError(name)


def raw_table():
    h = HEADER
    return zimage.inflate(kernel[h['reloc_offset']:h['reloc_offset'] + h['reloc_size']], h['reloc_bytes'])


@case('table')
def _():
    wide, narrow = zimage.relocations(kernel)
    table, lo, _, _ = kaslr.extract((OUT / 'kernel-relocs.elf').read_bytes())
    assert lo == 0xFFFFFFFF80100000
    assert set(wide) == {o for o, k in table.items() if k == 0} and set(narrow) == {o for o, k in table.items() if k == 1}, 'table != kaslr.py extraction'
    assert len(wide) > 5000 and len(narrow) > 5000, (len(wide), len(narrow))
    exe = host_tool(); image = WORK / 'image.bin'; image.write_bytes(flat); table_file = WORK / 'table.bin'; table_file.write_bytes(raw_table())
    sites = set()
    for o in wide: sites.update(range(o, o + 8))
    for o in narrow: sites.update(range(o, o + 4))
    for slide in (0x200000, 0x10E00000, MAX_SLIDE):
        out = WORK / 'slid.bin'
        result = subprocess.run([str(exe), str(image), str(table_file), f'{slide:x}', str(out)], capture_output=True, text=True)
        assert result.returncode == 0 and result.stdout.strip() == 'ok', result.stdout
        got = out.read_bytes(); want = zimage.slid(kernel, slide)
        want = want[:HEADER['kaslr_offset'] + 8] + flat[HEADER['kaslr_offset'] + 8:HEADER['kaslr_offset'] + 16] + want[HEADER['kaslr_offset'] + 16:]
        assert got == want, f'C applier != zimage.slid at slide {slide:#x}'
        differ = [i for i in range(len(flat)) if got[i] != flat[i]]
        assert differ and all(i in sites for i in differ), 'bytes changed outside relocation sites'
        out.unlink()
    good = raw_table()
    count64, count32 = struct.unpack_from('<II', good)
    hostile = {'truncated': good[:len(good) // 2], 'empty': b'', 'counts': struct.pack('<II', count64 + 1, count32) + good[8:],
               'extra-bytes': good + b'\x01', 'endless-uleb': good[:8] + b'\xff' * 12,
               'out-of-range': struct.pack('<II', 1, 0) + bytes([0x80 | (len(flat) & 0x7F), 0x80 | (len(flat) >> 7 & 0x7F), len(flat) >> 14])}
    for name, data in hostile.items():
        table_file.write_bytes(data)
        result = subprocess.run([str(exe), str(image), str(table_file), '200000', str(WORK / 'x.bin')], capture_output=True, text=True)
        lines = result.stdout.split('\n')
        assert result.returncode == 1 and 'KASLR relocation' in lines[0] and lines[1] == 'untouched', (name, result.stdout)
    for p in (image, table_file): p.unlink()
    print(f'  {len(wide)} 64-bit + {len(narrow)} 32-bit sites; C applier exact at 3 slides; {len(hostile)} hostile tables refused untouched')


@case('identity')
def _():
    offset = HEADER['kaslr_offset']
    magic, slide, flags, slots = struct.unpack_from('<8sQII', flat, offset)
    text_start, rodata_end = struct.unpack_from('<QQ', flat, offset + 56)
    assert magic == b'NXKASLR1' and slide == 0 and flags == 0, (magic, slide, flags)
    digest = hashlib.sha256(flat[text_start - 0xFFFFFFFF80100000:rodata_end - 0xFFFFFFFF80100000]).digest()
    assert flat[offset + 24:offset + 56] == digest, 'build identity mismatch'
    assert (OUT / 'kernel-flat.bin').read_bytes() == flat, 'kernel-flat.bin is not the packed image'


@case('choose')
def _():
    exe = host_tool()
    def choose(options, value=0):
        return subprocess.run([str(exe), 'choose', options, f'{value:x}'], capture_output=True, text=True, check=True).stdout.split()
    assert choose('quiet nokaslr x') == ['ok', '0', '2'], choose('quiet nokaslr x')
    assert choose('kaslr.slide=0x200000') == ['ok', '200000', '4'] and choose(f'kaslr.slide={MAX_SLIDE}') == ['ok', f'{MAX_SLIDE:x}', '4']
    for bad in ('kaslr.slide=0x100000', f'kaslr.slide={MAX_SLIDE + 0x200000:#x}', 'kaslr.slide=12q', 'kaslr.slide='):
        out = subprocess.run([str(exe), 'choose', bad, '0'], capture_output=True, text=True, check=True).stdout
        assert out.startswith('kaslr.slide= is not'), (bad, out)
    assert choose('xnokaslr nokaslrx', 1 << 40)[2] == 'a1', 'a word containing nokaslr must not disable KASLR'
    seen = set()
    rng = random.Random(7)
    for _ in range(60 if QUICK else 400):
        status, slide, flags = choose('', rng.getrandbits(64))
        slide = int(slide, 16)
        assert status == 'ok' and slide % 0x200000 == 0 and slide <= MAX_SLIDE and int(flags, 16) & 1, (slide, flags)
        seen.add(slide)
    assert len(seen) > (40 if QUICK else 250), len(seen)
    print(f'  {len(seen)} distinct slides of {SLOTS} slots from the random draws')


def qemu(tag, *, uefi=False, cmdline=None, cpu='max', smp=1, memory=256, disk=None, expect=33, timeout=300, whpx=False, extra=()):
    serial = WORK / (tag + '.log'); serial.unlink(missing_ok=True)
    command = [str(QEMU), *(['-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+rdrand' + build.host_cpu_flags()] if whpx else ['-cpu', cpu]),
               '-smp', str(smp), '-m', str(memory), '-display', 'none', '-vga', 'none', '-device', 'virtio-vga', '-serial', f'file:{serial}',
               '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', *extra]
    if uefi:
        command += ['-machine', 'q35', '-bios', str(build.ovmf_unified()), '-drive', f'if=none,id=esp,format=raw,snapshot=on,file={OUT / "nexus64-uefi.img"}',
                    '-device', 'ide-hd,drive=esp,bus=ide.2,bootindex=0']
        if disk: command += ['-drive', f'if=none,id=apps,format=raw,file={disk}', '-device', 'ide-hd,drive=apps,bus=ide.0']
    else:
        command += ['-drive', f'file={OUT / "nexus64.img"},format=raw,if=floppy,readonly=on', '-boot', 'a']
        if disk: command += ['-drive', f'file={disk},format=raw,if=ide']
    if cmdline: command += ['-fw_cfg', f'name=opt/nexus/cmdline,string={cmdline}']
    start = time.monotonic()
    proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        output = proc.communicate(timeout=timeout)[0]
    except subprocess.TimeoutExpired:
        proc.kill(); output = proc.communicate()[0]
        raise AssertionError(f'{tag}: timed out\n{serial.read_text(errors="replace")[-3000:]}\n{output!r}')
    log = serial.read_text(errors='replace')
    assert proc.returncode == expect, (tag, proc.returncode, output, log[-4000:])
    print(f'  {tag}: exit {proc.returncode} in {time.monotonic() - start:.1f}s', flush=True)
    return log


def kaslr_line(log):
    m = re.search(r'\[64\] KASLR (.*?) slide=(0x[0-9A-F]+) text=(0x[0-9A-F]+)(.*)', log)
    assert m, log[:3000]
    slide, text = int(m.group(2), 16), int(m.group(3), 16)
    assert text == 0xFFFFFFFF80100000 + slide and slide % 0x200000 == 0 and slide <= MAX_SLIDE, m.group(0)
    return m.group(1), slide, m.group(4)


def passed(log, disk=False):
    assert '[64] ALL TESTS PASSED' in log and '[64] FAIL' not in log and 'KERNEL_FAULT' not in log, log[-4000:]
    if disk: assert '[64] DISK TESTS PASSED' in log, log[-4000:]


@case('bios_forced')
def _():
    for slide in (0x200000, MAX_SLIDE):
        log = qemu(f'bios_forced_{slide:x}', cmdline=f'kaslr.slide={slide:#x}'); passed(log)
        state, got, _ = kaslr_line(log); assert state.startswith('forced') and got == slide, (state, got)
    log = qemu('bios_nokaslr', cmdline='nokaslr'); passed(log)
    state, got, _ = kaslr_line(log); assert state == 'off (nokaslr)' and got == 0, state
    log = qemu('bios_invalid', cmdline='kaslr.slide=0x300000', expect=39, timeout=60)
    assert '[zboot] cannot start the kernel: kaslr.slide= is not a 2 MiB multiple' in log and 'NexusOS native' not in log, log


@case('bios_random')
def _():
    slides = []
    for i in range(3 if QUICK else 6):
        log = qemu(f'bios_random_{i}'); passed(log)
        state, slide, rest = kaslr_line(log)
        assert state == 'on' and 'by=bios-stub' in rest and 'rdrand' in rest and 'tsc' in rest and 'WEAK' not in rest, (state, rest)
        slides.append(slide)
    assert len(set(slides)) >= len(slides) - 1, slides
    print('  slides (MiB):', [s >> 20 for s in slides])


@case('weak')
def _():
    log = qemu('weak', cpu='qemu64,-rdrand'); passed(log)
    state, slide, rest = kaslr_line(log)
    assert state == 'on' and 'entropy=tsc' in rest and 'WEAK' in rest, rest


@case('uefi')
def _():
    slides = []
    for i in range(2):
        log = qemu(f'uefi_random_{i}', uefi=True, extra=('-device', 'virtio-rng-pci')); passed(log)
        state, slide, rest = kaslr_line(log)
        assert state == 'on' and 'by=uefi' in rest and 'efi-rng' in rest and 'KASLR: random slide applied' in log, (state, rest)
        slides.append(slide)
    log = qemu('uefi_forced', uefi=True, cmdline=f'kaslr.slide={MAX_SLIDE:#x}'); passed(log)
    assert kaslr_line(log)[1] == MAX_SLIDE
    log = qemu('uefi_nokaslr', uefi=True, cmdline='nokaslr'); passed(log)
    assert kaslr_line(log)[:2] == ('off (nokaslr)', 0)
    print('  random slides (MiB):', [s >> 20 for s in slides])


@case('smp')
def _():
    for uefi in (False, True):
        log = qemu('smp_' + ('uefi' if uefi else 'bios'), uefi=uefi, smp=4, cmdline=f'kaslr.slide={MAX_SLIDE:#x}'); passed(log)
        assert kaslr_line(log)[1] == MAX_SLIDE and '[64] SMP: 4 CPUs online' in log, log[-3000:]


def disk_with(marker):
    disk = WORK / 'apps.img'; shutil.copyfile(OUT / 'apps64.img', disk)
    (WORK / 'marker').write_bytes(b'1')
    module('kb_fatput', ROOT / 'userland/fatput.py').main(['fatput', str(disk), 'put', str(WORK / 'marker'), marker])
    return disk


@case('kallsyms')
def _():
    slide = 0x2A400000
    disk = disk_with('nexus/test-kptr')
    log = qemu('kallsyms', cmdline=f'kaslr.slide={slide:#x}', disk=disk, memory=512, timeout=600); disk.unlink()
    assert kaslr_line(log)[1] == slide and '[64] KPTR USER PASS' in log, log[-3000:]
    m = re.search(r'\[64\] KPTR native_dispatch=([0-9a-fA-F]{16})', log)
    assert m and int(m.group(1), 16) == elf_symbol('native_dispatch') + slide, (m and m.group(1), hex(elf_symbol('native_dispatch') + slide))


@case('symbolize')
def _():
    slide = 0x13600000
    disk = disk_with('nexus/test-kguard')
    log = qemu('symbolize', cmdline=f'kguard.probe kaslr.slide={slide:#x}', disk=disk, memory=512, timeout=300); disk.unlink()
    assert '[64] KGUARD CAMPAIGN PASSED' in log and kaslr_line(log)[1] == slide, log[-3000:]
    faults = re.findall(r'\[64\] KERNEL_FAULT .*? rip=(0x[0-9A-F]+)', log)
    assert faults, log[-3000:]
    table = ksym.symbols(OUT / 'kernel.elf'); starts = [t[0] for t in table]
    names = [ksym.lookup(table, starts, int(rip, 16) - slide) for rip in faults]
    assert all(names) and all(int(rip, 16) - slide < 0xFFFFFFFF80800000 for rip in faults), (faults, names)
    out = subprocess.run([sys.executable, '-I', str(HERE / 'ksymbolize.py'), str(WORK / 'symbolize.log')], capture_output=True, text=True, check=True).stdout
    assert all(n in out for n in names), out[-2000:]
    print('  kernel faults symbolized:', sorted(set(n.split('+')[0] for n in names)))


@case('whpx')
def _():
    if not WHPX or not build.whpx_available(): print('  (skipped: --whpx not given or WHPX unavailable)'); return
    for uefi in (False, True):
        for cmdline in (None, f'kaslr.slide={MAX_SLIDE:#x}'):
            log = qemu('whpx_' + ('uefi' if uefi else 'bios') + ('_max' if cmdline else ''), uefi=uefi, smp=4, whpx=True, cmdline=cmdline); passed(log)
            state, slide, _ = kaslr_line(log)
            assert (slide == MAX_SLIDE) if cmdline else state == 'on', (state, slide)


shutil.rmtree(WORK / 'kaslr_boot_test.exe', ignore_errors=True); (WORK / 'kaslr_boot_test.exe').unlink(missing_ok=True)
print(f'PASS kaslr boot: {len(results)} cases ({", ".join(results)})')
