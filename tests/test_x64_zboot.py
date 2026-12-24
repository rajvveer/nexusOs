"""Compressed kernel image: kernel.bin version 2 (arch/x86_64/zimage.py, zboot.asm + zboot.c BIOS stub, inflate.h,
uefi/bootx64.c). Run after `arch/x86_64/build.py build`.

python -I tests/test_x64_zboot.py [work dir] [--quick] [--whpx]

Cases:
  format        out/kernel.bin has a version-2 NXKRNL64 header, unpacks to out/kernel-flat.bin (CRC-32), fits the 2.88 MB
                floppy with >= 1.5 MB to spare; the floppy, the ESP image and the ISO carry exactly this file
  inflate       host builds (x86-64 and i686, UBSan traps) of inflate.h: zlib streams (levels 0-9, every strategy, small
                windows, stored/fixed/dynamic blocks, empty data, the kernel image) unpack exactly; hostile streams
                (truncations, bit flips, random bytes, too-small output buffers) get zlib's accept/reject verdict and the
                decoder never writes outside its output buffer
  bios_corrupt  the floppy with one payload byte changed: the stub refuses it ("[zboot] cannot start the kernel"), exit 39
  bios_short    stage 2 told to load fewer sectors than kernel.bin has: the stub refuses the truncated image
  uefi_corrupt  the same changed kernel.bin on an ESP: BOOTX64.EFI refuses it before ExitBootServices
  flat_v1       the flat image (header version 1, out/kernel-flat.bin) still boots on both paths (BIOS: from the floppy
                while it fits, else from a GPT disk - usbboot.asm + stage 2 over INT 13h LBA - as the merged kernel is
                too large for a flat floppy since wave 3)
  headroom      the kernel re-linked with +1.5 MiB of code (a copy of its own .text, compresses like code) in .rodata:
                text/rodata end above 4 MiB, image + BSS above 6 MiB (both limits before wave 3) -> BIOS floppy + UEFI boot
  headroom_max  as headroom, plus BSS up to 16 KiB below the 8 MiB limit -> BIOS floppy + UEFI boot
Every boot runs the kernel's self-tests to "[64] ALL TESTS PASSED" (TCG; --whpx adds WHPX runs of the main cases).
"""
from pathlib import Path
import importlib.util
import json
import os
import random
import shutil
import struct
import subprocess
import sys
import time
import zlib

ROOT = Path(__file__).resolve().parents[1]
HOST_TOOL = ['cargo', 'run', '--quiet', '--release', '--locked', '--manifest-path', ROOT / 'userland/native/Cargo.toml', '--bin']
HERE = ROOT / 'arch/x86_64'
OUT = HERE / 'out'
QEMU = Path(r'C:\Program Files\qemu\qemu-system-x86_64.exe')
args = [a for a in sys.argv[1:] if not a.startswith('--')]
WORK = Path(args[0]) if args else OUT / 'zboot-test'
QUICK = '--quick' in sys.argv
WHPX = '--whpx' in sys.argv
WORK.mkdir(parents=True, exist_ok=True)


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec); spec.loader.exec_module(value); return value


build = module('zb_build', HERE / 'build.py')
zimage = module('zb_zimage', HERE / 'zimage.py')
results = []


def case(name):
    def wrap(function):
        start = time.monotonic()
        function()
        results.append(name)
        print(f'PASS {name} ({time.monotonic() - start:.1f}s)', flush=True)
    return wrap


def floppy(kernel, path, sectors=None):
    boot = (OUT / 'boot.bin').read_bytes(); stage2 = bytearray((OUT / 'boot2.bin').read_bytes())
    struct.pack_into('<H', stage2, 0x7F4, sectors or (len(kernel) + 511) // 512)
    assert len(kernel) <= build.KERNEL_MAX, ('kernel.bin does not fit the floppy', len(kernel))
    path.write_bytes((boot + bytes(stage2) + kernel).ljust(build.FLOPPY_BYTES, b'\0'))
    return path


def esp(kernel, path):
    source = WORK / 'esp-kernel.bin'; source.write_bytes(kernel)
    subprocess.run([*HOST_TOOL, 'mkuefi', '--', str(OUT / 'BOOTX64.EFI'), str(source), str(path)], check=True,
                   stdout=subprocess.DEVNULL)
    source.unlink()
    return path


def qemu(tag, *, image=None, esp_image=None, disk=None, expect=33, timeout=240, whpx=False, memory=256, until=None):
    """Boot and wait for QEMU's exit status `expect`, or (until=(marker, count)) for the marker's count-th serial line."""
    serial = WORK / (tag + '.log'); serial.unlink(missing_ok=True)
    command = [str(QEMU), *(['-accel', 'whpx,kernel-irqchip=off', '-cpu', 'qemu64,+rdrand'] if whpx else ['-cpu', 'max']),
               '-m', str(memory), '-display', 'none', '-vga', 'none', '-device', 'virtio-vga', '-serial', f'file:{serial}',
               '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
    if esp_image:
        command += ['-machine', 'q35', '-bios', str(build.ovmf_unified()), '-drive', f'if=none,id=esp,format=raw,snapshot=on,file={esp_image}',
                    '-device', 'ide-hd,drive=esp,bus=ide.2,bootindex=0']
    elif disk:   # a GPT disk (build.py usb-image) on the BIOS: usbboot.asm, stage 2 from the BIOS boot partition
        command += ['-drive', f'file={disk},format=raw,if=ide,snapshot=on', '-boot', 'c']
    else:
        command += ['-drive', f'file={image},format=raw,if=floppy,readonly=on', '-boot', 'a']
    start = time.monotonic()
    proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if until:
        while time.monotonic() - start < timeout and proc.poll() is None:
            if serial.exists() and serial.read_text(errors='replace').count(until[0]) >= until[1]: break
            time.sleep(0.2)
        time.sleep(1); proc.kill(); proc.communicate()
        log = serial.read_text(errors='replace')
        assert log.count(until[0]) >= until[1], (tag, 'marker not reached', log[-4000:])
        print(f'  {tag}: "{until[0]}" x{until[1]} after {time.monotonic() - start:.1f}s', flush=True)
        return log
    try:
        output = proc.communicate(timeout=timeout)[0]
    except subprocess.TimeoutExpired:
        proc.kill(); output = proc.communicate()[0]
        raise AssertionError(f'{tag}: timed out\n{serial.read_text(errors="replace")[-3000:]}\n{output!r}')
    log = serial.read_text(errors='replace')
    assert proc.returncode == expect, (tag, proc.returncode, output, log[-4000:])
    print(f'  {tag}: exit {proc.returncode} in {time.monotonic() - start:.1f}s', flush=True)
    return log


def selftests_passed(log):
    assert '[64] ALL TESTS PASSED' in log and '[64] FAIL' not in log and 'KERNEL_FAULT' not in log, log[-4000:]
    assert log.count('[64] USER_FAULT') == 6, log[-4000:]


kernel = (OUT / 'kernel.bin').read_bytes()
flat = (OUT / 'kernel-flat.bin').read_bytes()


@case('format')
def _():
    at, h = zimage.find_header(kernel)
    assert h['version'] == 2 and h['method'] == 1 and h['file_size'] == len(kernel) and at < 0x10000, h
    assert zimage.unpack(kernel) == flat and h['image_size'] == len(flat) and h['image_crc32'] == zlib.crc32(flat), 'unpack mismatch'
    _, inner = zimage.find_header(flat)
    assert inner['version'] == 1 and (inner['entry64'], inner['memory_end'], inner['trampoline']) == (h['entry64'], h['memory_end'], h['trampoline'])
    assert h['memory_end'] <= zimage.KERNEL_LIMIT and h['entry32'] == 0x100000, h
    floppy_room = build.KERNEL_MAX - len(kernel)
    assert floppy_room >= 256 * 1024, ('kernel.bin nearly fills the 2.88 MB floppy', floppy_room)   # 1.51 MB at delivery (wave 3)
    image = (OUT / 'nexus64.img').read_bytes()
    assert image[2560:2560 + len(kernel)] == kernel and struct.unpack_from('<H', image, 512 + 0x7F4)[0] == (len(kernel) + 511) // 512
    assert kernel in (OUT / 'nexus64-uefi.img').read_bytes() and kernel in (OUT / 'efiboot.img').read_bytes(), 'ESP images lack kernel.bin'
    assert kernel in (OUT / 'nexus64.iso').read_bytes(), 'ISO lacks kernel.bin'
    print(f'  kernel.bin {len(kernel):,} B (flat {len(flat):,} B, {len(kernel) / len(flat):.1%}); floppy headroom {floppy_room:,} B; '
          f'image + BSS end {h["memory_end"]:#x}, {zimage.KERNEL_LIMIT - h["memory_end"]:,} B below 8 MiB')


@case('inflate')
def _():
    rng = random.Random(1234)
    cases, expect = bytearray(), []

    def add(data, capacity, verdict, output=None):   # verdict: 'ok' (output must match), 'reject', 'too_long'
        cases.extend(struct.pack('<II', len(data), capacity) + data); expect.append((verdict, output, capacity))

    def zlib_verdict(stream, capacity):
        try:
            unpacker = zlib.decompressobj(-15); output = unpacker.decompress(stream, capacity + 1)
            if not unpacker.eof:
                if len(output) > capacity: return 'too_long', None
                return 'reject', None
            return ('ok', output) if len(output) <= capacity else ('too_long', None)
        except zlib.error:
            return 'reject', None

    text = b''.join(rng.choice([b'the ', b'kernel ', b'boot ', b'image ', b'\n', b'0123', b'NexusOS ']) for _ in range(40000))
    samples = [b'', b'a', bytes(70000), rng.randbytes(65536), text, flat[:200000], flat[len(flat) // 2:len(flat) // 2 + 300000]]
    if not QUICK: samples.append(flat)
    streams = []
    for data in samples:
        for level in (0, 1, 6, 9):
            for strategy in (zlib.Z_DEFAULT_STRATEGY, zlib.Z_FILTERED, zlib.Z_HUFFMAN_ONLY, zlib.Z_RLE, zlib.Z_FIXED):
                for wbits in ((-15, -9) if len(data) < 400000 else (-15,)):
                    if len(data) > 400000 and (level, strategy) != (9, zlib.Z_DEFAULT_STRATEGY): continue
                    packer = zlib.compressobj(level, zlib.DEFLATED, wbits, 9, strategy)
                    stream = packer.compress(data) + packer.flush()
                    add(stream, len(data), 'ok', data)
                    if data: add(stream, len(data) - 1, 'too_long')
                    add(stream + rng.randbytes(7), len(data) + 100, 'ok', data)   # trailing bytes after the final block
                    if len(data) < 100000: streams.append((stream, len(data)))
    add(b'', 10, 'reject'); add(b'\x03\x00', 0, 'ok', b'')   # empty input; an empty fixed block
    for stream, size in rng.sample(streams, min(40, len(streams))):
        for cut in sorted({rng.randrange(0, len(stream)) for _ in range(6)} | {len(stream) - 1}):
            add(stream[:cut], size + 64, *zlib_verdict(stream[:cut], size + 64))
        for _ in range(12):
            mutated = bytearray(stream); position = rng.randrange(len(mutated)); mutated[position] ^= 1 << rng.randrange(8)
            add(bytes(mutated), size + 64, *zlib_verdict(bytes(mutated), size + 64))
    for _ in range(300):
        junk = rng.randbytes(rng.randrange(1, 600))
        add(junk, 70000, *zlib_verdict(junk, 70000))
    (WORK / 'inflate-cases.bin').write_bytes(cases)
    zig = build.compiler()
    for target in ('x86_64-windows-gnu', 'x86-windows-gnu'):
        exe = WORK / f'zboot_inflate_test-{target}.exe'
        subprocess.run([str(zig), 'cc', '-target', target, '-O2', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined', '-fsanitize-trap=undefined',
                        str(ROOT / 'tests/zboot_inflate_test.c'), '-o', str(exe)], check=True)
        lines = subprocess.run([str(exe), str(WORK / 'inflate-cases.bin')], check=True, capture_output=True, text=True, timeout=600).stdout.split('\n')
        lines = [line for line in lines if line.strip()]
        assert len(lines) == len(expect), (target, len(lines), len(expect))
        counts = {'ok': 0, 'reject': 0, 'too_long': 0}
        for index, (line, (verdict, output, capacity)) in enumerate(zip(lines, expect)):
            status, produced, crc, guards = line.split()
            status, produced, guards = int(status), int(produced), int(guards)
            assert guards == 1, (target, index, 'wrote outside the output buffer')
            if verdict == 'ok':
                assert status == 0 and produced == len(output) and int(crc, 16) == zlib.crc32(output), (target, index, line, len(output))
            elif verdict == 'too_long':
                assert status == -2, (target, index, line, 'expected INFLATE_TOO_LONG')
            else:
                assert status in (-1, -3), (target, index, line, 'zlib rejects this stream')
            counts[verdict] += 1
        exe.unlink()
        print(f'  {target}: {len(lines)} streams: {counts["ok"]} unpacked exactly, {counts["reject"]} rejected, {counts["too_long"]} too long')
    (WORK / 'inflate-cases.bin').unlink()


def corrupted():
    _, h = zimage.find_header(kernel)
    damaged = bytearray(kernel); damaged[h['payload_offset'] + h['payload_size'] // 2] ^= 0x5A
    return bytes(damaged)


@case('bios_corrupt')
def _():
    image = floppy(corrupted(), WORK / 'corrupt.img')
    log = qemu('bios_corrupt', image=image, expect=39, timeout=120)
    assert '[zboot] cannot start the kernel: ' in log and 'NexusOS native x86-64' not in log, log
    image.unlink()


@case('bios_short')
def _():
    image = floppy(kernel, WORK / 'short.img', sectors=(len(kernel) + 511) // 512 - 64)   # 32 KiB of the payload never loaded
    log = qemu('bios_short', image=image, expect=39, timeout=120)
    assert '[zboot] cannot start the kernel: ' in log and 'NexusOS native x86-64' not in log, log
    image.unlink()


@case('uefi_corrupt')
def _():
    image = esp(corrupted(), WORK / 'corrupt-esp.img')
    # refused, then the firmware's shell runs STARTUP.NSH -> the loader again: it must be refused the same way (the first
    # attempt gave its kernel range back, else "kernel range 0x100000.. is in use by the firmware")
    log = qemu('uefi_corrupt', esp_image=image, timeout=180, until=('compressed image is corrupt', 2))
    assert '[uefi] boot services exited' not in log and 'NexusOS native x86-64' not in log and 'is in use by the firmware' not in log, log[-3000:]
    image.unlink()


@case('flat_v1')
def _():
    if len(flat) <= build.KERNEL_MAX:
        image = floppy(flat, WORK / 'flat.img')
        selftests_passed(qemu('flat_v1_bios', image=image)); image.unlink()
    else:   # wave 3: the flat image outgrew the floppy; the GPT disk's BIOS boot partition (8 MiB) carries it
        usbimage = module('zb_usbimage', HERE / 'usbimage.py')
        source = WORK / 'flat-kernel.bin'; source.write_bytes(flat); disk = WORK / 'flat-gpt.img'
        stage2 = bytearray((OUT / 'boot2.bin').read_bytes())   # kernel_sectors (0x7F4): the flat image's count, not the floppy default
        struct.pack_into('<H', stage2, 0x7F4, (len(flat) + 511) // 512); (WORK / 'flat-boot2.bin').write_bytes(bytes(stage2))
        usbimage.build_image(disk, None, OUT / 'apps64.img', kernel=source, stage2=WORK / 'flat-boot2.bin')
        source.unlink(); (WORK / 'flat-boot2.bin').unlink()
        log = qemu('flat_v1_bios_disk', disk=disk, timeout=900)
        assert '[64] ALL TESTS PASSED' in log and 'KERNEL_FAULT' not in log and '[64] FAIL:' not in log, log[-4000:]
        assert 'BOOT source=BIOS' in log and '[zboot] kernel unpacked' not in log, log[-3000:]   # stage 2 ran the v1 image itself
        disk.unlink()
    image = esp(flat, WORK / 'flat-esp.img')
    log = qemu('flat_v1_uefi', esp_image=image); selftests_passed(log)
    assert 'compressed image unpacked' not in log, log[-3000:]
    image.unlink()


@case('boot')
def _():
    log = qemu('bios', image=OUT / 'nexus64.img'); selftests_passed(log)
    assert '[zboot] kernel unpacked: ' in log and 'CRC-32 ok' in log, log[:2000]
    log = qemu('uefi', esp_image=OUT / 'nexus64-uefi.img'); selftests_passed(log)
    assert 'KERNEL.BIN: compressed image unpacked (' in log, log[:4000]
    if WHPX and build.whpx_available():
        selftests_passed(qemu('bios_whpx', image=OUT / 'nexus64.img', whpx=True))
        selftests_passed(qemu('uefi_whpx', esp_image=OUT / 'nexus64-uefi.img', whpx=True))


def relink(tag, rodata, bss):
    """The kernel linked like build.py does (two passes for /proc/kallsyms) with a filler object: `rodata` bytes of
    code copied from the kernel's own .text into .rodata and `bss` more bytes of BSS. Returns the zimage kernel.bin."""
    work = WORK / tag; work.mkdir(exist_ok=True)
    link = json.loads((OUT / 'kernel-link.json').read_text())
    objects = [o for o in link['objs'] if not o.endswith('kallsyms_blob.o')]
    text = flat[:0x200000]
    (work / 'filler.bin').write_bytes((text * (rodata // len(text) + 1))[:rodata])
    (work / 'filler.asm').write_text('bits 64\nsection .rodata\nglobal zboot_test_filler\nalign 16\nzboot_test_filler: incbin "filler.bin"\n'
                                     f'section .bss\nalignb 4096\nzboot_test_bss: resb {bss}\n')
    nasm = ROOT / 'tools/nasm-2.16.01/nasm.exe'
    subprocess.run([str(nasm), '-f', 'elf64', 'filler.asm', '-o', 'filler.o'], cwd=work, check=True)
    shutil.copyfile(HERE / 'kallsyms_blob.asm', work / 'kallsyms_blob.asm')
    command = [link['zig'], 'cc', '-target', 'x86_64-freestanding-none', '-nostdlib', '-static', '-Wl,--build-id=none', '-Wl,-e,start32',
               '-Wl,-T,' + link['script']]
    subprocess.run([*command, *objects, str(work / 'filler.o'), '-o', str(work / 'pass1.elf')], check=True)
    subprocess.run([*HOST_TOOL, 'gen-kallsyms', '--', str(work / 'pass1.elf'), str(work / 'kallsyms.bin')], check=True,
                   stdout=subprocess.DEVNULL)
    subprocess.run([str(nasm), '-f', 'elf64', 'kallsyms_blob.asm', '-o', 'kallsyms_blob.o'], cwd=work, check=True)
    subprocess.run([*command, *objects, str(work / 'filler.o'), str(work / 'kallsyms_blob.o'), '-o', str(work / 'kernel.elf')], check=True)
    subprocess.run([link['zig'], 'ld.lld', '--emit-relocs', '-T', link['script'], '-e', 'start32', '--build-id=none', '-static',   # the KASLR table
                    '-o', str(work / 'kernel-relocs.elf'), *objects, str(work / 'filler.o'), str(work / 'kallsyms_blob.o')], check=True)
    grown = build.flat_kernel((work / 'kernel.elf').read_bytes())
    packed, _ = zimage.pack((OUT / 'zboot.bin').read_bytes(), grown, (work / 'kernel-relocs.elf').read_bytes())
    _, h = zimage.find_header(packed)
    print(f'  {tag}: flat {len(grown):,} B (+{len(grown) - len(flat):,}), kernel.bin {len(packed):,} B (floppy headroom '
          f'{build.KERNEL_MAX - len(packed):,} B), image + BSS end {h["memory_end"]:#x}')
    shutil.rmtree(work)
    return packed, h


def grown_boots(tag, packed):
    image = floppy(packed, WORK / (tag + '.img'))
    log = qemu(tag + '_bios', image=image); selftests_passed(log); image.unlink()
    assert '[zboot] kernel unpacked: ' in log and '[64] KASLR on slide=' in log, log[:3000]
    image = esp(packed, WORK / (tag + '-esp.img'))
    log = qemu(tag + '_uefi', esp_image=image); selftests_passed(log); image.unlink()
    print(f'  {tag}_uefi: kernel range ' + ('was boot-services memory (copied after ExitBootServices)' if 'copying after exit' in log else 'allocated in place'))


@case('headroom')
def _():
    packed, h = relink('headroom', 0x180000, 0)
    assert h['memory_end'] > 0x600000, 'filler did not pass the old 6 MiB bound'
    grown_boots('headroom', packed)


@case('headroom_max')
def _():
    _, h0 = zimage.find_header(kernel)
    packed, h = relink('headroom_max', 0x180000, 0)
    packed, h = relink('headroom_max', 0x180000, zimage.KERNEL_LIMIT - 0x4000 - h['memory_end'])
    assert zimage.KERNEL_LIMIT - 0x5000 < h['memory_end'] <= zimage.KERNEL_LIMIT, hex(h['memory_end'])
    grown_boots('headroom_max', packed)


print(f'PASS zboot: {len(results)} cases ({", ".join(results)})')
