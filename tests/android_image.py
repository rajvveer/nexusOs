"""Build the Android container disk for NexusOS tests (Waydroid images on an ext4 root).

    python -I tests/android_image.py SYSTEM.img VENDOR.img OUTPUT.img [--size-mib 4096]

OUTPUT is a NexusOS ext4 root (arch/x86_64/out/apps64.img converted with userland/fat2ext4.py, so /bin, the C
library and the test programs are there) that also carries /android: the Waydroid LineageOS system image (system as
root: /init, /system, /apex ...) with the vendor image at /android/vendor, owners and modes kept. This is the tree
LXC gives Waydroid as its root; arch/x86_64/android_user.c (/bin/android64) does the rest of LXC's work at run time.
/android/vendor/waydroid.prop is replaced by the properties Waydroid's host tool generates for a mainline kernel
without ashmem and a GPU. SELinux labels (security.* xattrs) are not copied: NexusOS has no SELinux and Waydroid's
init runs without it.
"""
from pathlib import Path
import argparse, importlib.util, stat, sys, time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'arch/x86_64/out'


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


ext4lib = module('ext4lib', ROOT / 'userland/ext4lib.py')
fat2ext4 = module('fat2ext4', ROOT / 'userland/fat2ext4.py')

WAYDROID_PROP = b'''# NexusOS: what Waydroid's host tool writes for a mainline kernel without a GPU (tools/helpers/lxc.py
# make_base_props); this vendor image has no SwiftShader EGL, so GLES is ANGLE on SwiftShader Vulkan (pastel). Not its
# debug.stagefright.ccodec=0: OMX's codec service is 32-bit, Codec2's software codecs (mediaswcodec) are not.
ro.hardware.gralloc=default
ro.hardware.egl=angle
ro.hardware.vulkan=pastel
ro.hardware.camera=v4l2
ro.sf.lcd_density=160
dalvik.vm.dex2oat64.enabled=true
waydroid.active_apps=Waydroid
persist.waydroid.multi_windows=false
waydroid.stub_sensors_hal=1
ro.opengles.version=196608
ro.vndk.lite=true
sys.use_memfd=true
waydroid.host.uid=1000
waydroid.host.gid=1000
waydroid.tools_version=nexusos
'''
# Multi-window (Aurora integration): every Android task is a window of its own (hwcomposer: xdg_toplevel app_id
# "waydroid.<package>", title = the app's label; the launcher never gets one) and nothing is shown until an app is
# launched (waydroid.active_apps "none"; the host sets it to the package before IPlatform.launchApp, as
# `waydroid app launch`). Aurora has the wl_subcompositor this needs.
WAYDROID_PROP_MULTI = WAYDROID_PROP.replace(b'waydroid.active_apps=Waydroid\npersist.waydroid.multi_windows=false\n',
                                            b'waydroid.active_apps=none\npersist.waydroid.multi_windows=true\n')
assert WAYDROID_PROP_MULTI != WAYDROID_PROP


# SystemUI (AppOpsControllerImpl.setListening) iterates AppOpsManager.getPackagesForOps without a null check, and
# AppOpsService answers null while no package has any of the ops it watches recorded: on a first boot that is a
# NullPointerException in KeyguardService and a SystemUI crash loop. One recorded op of the system package (op 24,
# SYSTEM_ALERT_WINDOW, at its default mode: no behaviour changes) makes the answer a list. Only when Android has not
# written its own state yet.
APPOPS_XML = b"""<?xml version='1.0' encoding='utf-8' standalone='yes' ?>
<app-ops v="1">
<pkg n="android">
<uid n="1000">
<op n="24" />
</uid>
</pkg>
</app-ops>
"""


# 64-bit only: NexusOS runs no 32-bit ELF programs (no ia32 system call layer), so the 32-bit ABI is removed from the
# build properties (no zygote_secondary, no boringssl_self_test32 whose failure reboots init) and init.zygote64.rc,
# which this image lacks, is the 64-bit half of init.zygote64_32.rc.
PROP_FILES = ('system/build.prop', 'vendor/build.prop', 'vendor/odm/etc/build.prop')


# Waydroid's audio HAL (audio.primary.waydroid, alsa-lib) plays to and records from the ALSA PCM "pulse", alsa-plugins'
# PulseAudio client. NexusOS runs no PulseAudio: its kernel's ALSA card 0 (arch/x86_64/sound.c) mixes every client
# itself, so "pulse" is that card, through alsa-lib's plug converter (android_user.c makes the /dev/snd nodes).
ASOUND_CONF = b"""# NexusOS: Android's sound goes to the kernel's ALSA card 0 (it mixes Android with the desktop's other programs)
pcm.!pulse {
    type plug
    slave.pcm "hw:0,0"
}
ctl.!pulse {
    type hw
    card 0
}
"""

# Waydroid's audio HAL opens its ALSA output with exactly 1024 frames (21 ms: it fed PulseAudio, which buffers again).
# Here it plays straight to the card, and QEMU's HD Audio copies up to 2048 frames beyond the DMA position it reports,
# so 1024 frames cannot stay ahead of it (silence, then xruns: 14 in a 3 s tone). The one S16 case of its
# start_output_stream, `mov ebx, 1024 * 2` (bytes of 1024 frames of one channel), asks 4096 frames instead (85 ms, the
# size Chrome asks). Only this exact build (sha256) is changed; another value already at the site is replaced.
AUDIO_HAL = '/vendor/lib64/hw/audio.primary.waydroid.so'
AUDIO_HAL_SHA256 = 'f44860755c9674289322cf1394477a1c840be312dc795a85b932ae98d487072d'
AUDIO_HAL_SITE, AUDIO_HAL_OLD, AUDIO_HAL_NEW = 0x2e65, bytes.fromhex('bb00080000'), bytes.fromhex('bb00200000')


def audio_hal_patched(data):
    """The HAL with its 4096-frame output buffer, or None (another build, or already patched)."""
    import hashlib
    if data is None or len(data) < AUDIO_HAL_SITE + 5: return None
    site = data[AUDIO_HAL_SITE:AUDIO_HAL_SITE + 5]
    if site == AUDIO_HAL_NEW or site[0] != 0xbb or site[3:] != bytes(2): return None
    original = data[:AUDIO_HAL_SITE] + AUDIO_HAL_OLD + data[AUDIO_HAL_SITE + 5:]
    if hashlib.sha256(original).hexdigest() != AUDIO_HAL_SHA256: return None
    return data[:AUDIO_HAL_SITE] + AUDIO_HAL_NEW + data[AUDIO_HAL_SITE + 5:]


# Waydroid's libhidlbase clears its cached service manager at the start of every defaultServiceManager1_2(bool) call
# (the host's and the container's manager can alternate) and, as AOSP does, copies it into the result only after the
# mutex is released. Two threads of one process asking together - the composer service does: its main thread registers
# IComposer while the Waydroid display thread registers IWaydroidDisplay - can interleave so that the second one clears
# the global between the first one's unlock and its copy. The first then gets null, registerAsService answers -38
# (INVALID_OPERATION), SurfaceFlinger waits for that service for ever and Android never finishes starting (seen once in
# about twenty starts). The same 48 bytes in another order: the copy and its incStrong, then the unlock. Both 64-bit
# copies are changed (the system's, and the VNDK's that vendor services load), each only as this exact build (sha256).
HIDL_LIBS = (
    ('/system/lib64/libhidlbase.so', 'e6c23b89817b32e6557e19ea824cd37970172a67e364bb36a4bea0c3e236341a', 0x5b0c0,
     '488b7c2410e8e65b0600488b0587550700488b38488b5c241848893b4885ff740f488b07480378e84889dee8f0580600',
     '488b0591550700488b38488b5c241848893b4885ff740f488b07480378e84889dee8fa580600488b7c2410e8c05b0600'),
    ('/system/apex/com.android.vndk.current/lib64/libhidlbase.so', '8b3cd61f5b1ba44190800f3a869798e0043546e1e19eb16baa5b9e91ee1622ab', 0x5b0b0,
     '488b7c2410e8665b0600488b0507550700488b38488b5c241848893b4885ff740f488b07480378e84889dee870580600',
     '488b0511550700488b38488b5c241848893b4885ff740f488b07480378e84889dee87a580600488b7c2410e8405b0600'),
)


def hidl_lib_patched(data, sha256, site, old, new):
    """The library with the copy made inside the lock, or None (another build, or already patched)."""
    import hashlib
    old, new = bytes.fromhex(old), bytes.fromhex(new)
    if data is None or data[site:site + len(old)] != old or hashlib.sha256(data).hexdigest() != sha256: return None
    return data[:site] + new + data[site + len(old):]

def without_32bit_services(rc, elf32):
    """An init .rc with every `service NAME PROGRAM` block whose PROGRAM is a 32-bit ELF made inert (see patch());
    idempotent."""
    import re
    out, inert = [], False
    for line in rc.split('\n'):
        m = re.match(r'service\s+\S+\s+(/\S+)', line)
        if m:
            inert = elf32(m.group(1)); out.append(line)
            if inert: out += ['    disabled', '    oneshot']
            continue
        if line[:1] not in ('', ' ', '\t', '#'): inert = False
        if inert and re.match(r'\s*(disabled|oneshot|onrestart|interface|critical)\b', line): continue
        out.append(line)
    return '\n'.join(out)


def patch(fs, log=print, multi_window=False, prefix='android'):
    """Idempotent edits of an Android root (ext4lib.Writer; the tree at `prefix`: /android of a NexusOS root, /rootfs of
    the Android disk); returns the changed paths."""
    import re
    changed = []
    def read(path):
        ino = fs.lookup(path); return None if ino is None else bytes(fs.read_file(fs.read_inode(ino)))
    for path in (prefix + '/' + p for p in PROP_FILES):
        data = read(path)
        if data is None: continue
        text = data.decode()
        text = re.sub(r'^(ro\.\w+\.product\.cpu\.abilist)=.*$', r'\1=x86_64', text, flags=re.M)
        text = re.sub(r'^(ro\.\w+\.product\.cpu\.abilist32)=.*$', r'\1=', text, flags=re.M)
        text = re.sub(r'^ro\.zygote=.*$', 'ro.zygote=zygote64', text, flags=re.M)
        if text.encode() != data:
            ino = fs.lookup(path); inode = fs.read_inode(ino)
            fs.put_bytes(text.encode(), path, inode.mode & 0o7777, inode.uid, inode.gid); changed.append(path)
    rc = read(prefix + '/system/etc/init/hw/init.zygote64_32.rc')
    if rc is not None and read(prefix + '/system/etc/init/hw/init.zygote64.rc') is None:
        first = rc.decode().split('\nservice zygote_secondary')[0].rstrip() + '\n'
        fs.put_bytes(first.encode(), prefix + '/system/etc/init/hw/init.zygote64.rc', 0o644, 0, 0)
        changed.append(prefix + '/system/etc/init/hw/init.zygote64.rc')
    # Services whose program is 32-bit cannot start (Waydroid's mediaserver, drmserver, OMX codecs and audio HAL
    # service): each such `service` block stays off - disabled (no class start), oneshot (no restart loop), without its
    # onrestart lines (the audio HAL's restarted audioserver every time), interface lines (no lazy start) and
    # `critical` (4 failures would reboot Android into the bootloader). Other blocks of the same file are kept.
    def elf32(path):
        data = read(prefix + path); return data is not None and data[:4] == b'\x7fELF' and data[4] == 1
    for directory in ('/vendor/etc/init', '/system/etc/init'):
        init_dir = fs.lookup(prefix + directory)
        for name, ino, kind in (fs.dir_entries(init_dir) if init_dir is not None else []):
            if not name.endswith(b'.rc') or kind != 1: continue
            rc = bytes(fs.read_file(fs.read_inode(ino))).decode(errors='replace')
            text = without_32bit_services(rc, elf32)
            if text != rc:
                fs.put_bytes(text.encode(), prefix + directory + '/' + name.decode(), 0o644, 0, 0)
                changed.append(prefix + directory + '/' + name.decode())
    # The audio HAL's service binary (/vendor/bin/hw/android.hardware.audio.service) is 32-bit; its implementation
    # libraries are in lib64 too. As passthrough HALs, audioserver (64-bit) loads them in its own process.
    manifest = read(prefix + '/vendor/etc/vintf/manifest.xml')
    if manifest is not None:
        text = manifest.decode()
        for name in ('android.hardware.audio', 'android.hardware.audio.effect'):
            text = re.sub(r'(<name>' + re.escape(name) + r'</name>\s*)<transport>hwbinder</transport>',
                          r'\1<transport arch="32+64">passthrough</transport>', text)
        # The OMX codec service is 32-bit too: undeclared, getService answers at once (declared, MediaProvider and every
        # MediaCodecList user waited for it for ever) and MediaCodec uses Codec2's software codecs (mediaswcodec, 64-bit).
        if elf32('/vendor/bin/hw/android.hardware.media.omx@1.0-service'):
            text = re.sub(r'\n[ \t]*<hal format="hidl">\s*<name>android\.hardware\.media\.omx</name>.*?</hal>', '', text, flags=re.S)
        if text.encode() != manifest:
            fs.put_bytes(text.encode(), prefix + '/vendor/etc/vintf/manifest.xml', 0o644, 0, 0)
            changed.append(prefix + '/vendor/etc/vintf/manifest.xml')
    # In audioserver the implementation loads in the sphal linker namespace, which reaches VNDK-SP but not these
    # VNDK-core libraries (closure from tools needed.py): a copy in /vendor/lib64, on the sphal search path.
    for lib in ('libaudioutils.so', 'libfmq.so', 'libmedia_helper.so', 'libspeexresampler.so', 'libtinyxml2.so'):
        if read(prefix + '/vendor/lib64/' + lib) is None:
            data = read(prefix + '/system/apex/com.android.vndk.current/lib64/' + lib)
            if data is not None:
                fs.put_bytes(data, prefix + '/vendor/lib64/' + lib, 0o644, 0, 0); changed.append(prefix + '/vendor/lib64/' + lib)
    if fs.lookup(prefix + '/system/etc') is not None and read(prefix + '/system/etc/asound.conf') != ASOUND_CONF:
        fs.put_bytes(ASOUND_CONF, prefix + '/system/etc/asound.conf', 0o644, 0, 0); changed.append(prefix + '/system/etc/asound.conf')
    hal = audio_hal_patched(read(prefix + AUDIO_HAL))
    if hal is not None:
        fs.put_bytes(hal, prefix + AUDIO_HAL, 0o644, 0, 0); changed.append(prefix + AUDIO_HAL)
    for path, sha256, site, old, new in HIDL_LIBS:
        lib = hidl_lib_patched(read(prefix + path), sha256, site, old, new)
        if lib is not None:
            inode = fs.read_inode(fs.lookup(prefix + path))
            fs.put_bytes(lib, prefix + path, inode.mode & 0o7777, inode.uid, inode.gid); changed.append(prefix + path)
    if fs.lookup(prefix + '/data') is not None and read(prefix + '/data/system/appops.xml') is None:
        fs.ensure_dir([*prefix.split('/'), 'data', 'system'], 0o775, 1000, 1000)
        fs.put_bytes(APPOPS_XML, prefix + '/data/system/appops.xml', 0o600, 1000, 1000); changed.append(prefix + '/data/system/appops.xml')
    # init.waydroid.rc, on persist.waydroid.multi_windows=true: bind-mounts /system/etc/hidden_xml/pc.xml over the empty
    # /system/etc/permissions/pc.xml (feature android.hardware.type.pc: keyboard and mouse first, desktop windowing). The
    # kernel binds directories only, so the content is put in place (the rc's mount then fails harmlessly); a
    # full-UI disk gets the empty file back.
    pc = read(prefix + '/system/etc/hidden_xml/pc.xml')
    if pc is not None and read(prefix + '/system/etc/permissions/pc.xml') != (pc if multi_window else b''):
        fs.put_bytes(pc if multi_window else b'', prefix + '/system/etc/permissions/pc.xml', 0o644, 0, 0)
        changed.append(prefix + '/system/etc/permissions/pc.xml')
    # iptables-restore without netfilter (arch/x86_64/android_iptables.c): netd's batches answered at once, no restarts
    stub = OUT / 'android_iptables.elf'
    if fs.lookup(prefix + '/system/bin') is not None and stub.is_file():
        data = stub.read_bytes()
        for name in ('iptables-restore', 'ip6tables-restore'):
            if read(prefix + '/system/bin/' + name) != data:
                fs.put_bytes(data, prefix + '/system/bin/' + name, 0o755, 0, 2000); changed.append(prefix + '/system/bin/' + name)
    prop = WAYDROID_PROP_MULTI if multi_window else WAYDROID_PROP
    if read(prefix + '/vendor/waydroid.prop') not in (None, prop):
        fs.put_bytes(prop, prefix + '/vendor/waydroid.prop', 0o644, 0, 0); changed.append(prefix + '/vendor/waydroid.prop')
    for c in changed: log(f'[android_image] patched /{c}')
    return changed


class Copier:
    def __init__(self, dst):
        self.dst = dst; self.links = {}; self.stats = {'files': 0, 'bytes': 0, 'dirs': 0, 'links': 0, 'nodes': 0}

    def copy_dir(self, src, src_ino, dst_ino, dst_inode, dst_parent, overrides=None, skip=()):
        entries = []
        for name, child, ft in sorted(src.dir_entries(src_ino)):
            if name in (b'.', b'..') or name in skip: continue
            if overrides and name in overrides:
                osrc, oino = overrides[name]
                inode = osrc.read_inode(oino); sino, source = oino, osrc
            else:
                inode = src.read_inode(child); sino, source = child, src
            mode, uid, gid = inode.mode, inode.uid, inode.gid
            kind = mode & 0o170000
            if kind == stat.S_IFDIR:
                cino, cinode = self.dst.begin_dir(dst_ino, mode & 0o7777, uid, gid)
                self.copy_dir(source, sino, cino, cinode, dst_ino, skip=(b'lost+found',) if source is not src or sino == ext4lib.ROOT_INO else ())
                entries.append((name, cino, 2)); self.stats['dirs'] += 1
            elif kind == stat.S_IFREG:
                key = (id(source), sino)
                if key in self.links:   # a hard link inside the image
                    cino = self.links[key]; i = self.dst.read_inode(cino); i.links += 1; self.dst.write_inode(cino, i)
                else:
                    data = source.read_file(inode)
                    cino = self.dst.make_file(data, len(data), mode & 0o7777, uid, gid, None, dst_ino)
                    self.links[key] = cino; self.stats['files'] += 1; self.stats['bytes'] += len(data)
                entries.append((name, cino, 1))
            elif kind == stat.S_IFLNK:
                target = bytes(inode.block[:inode.size]) if source.is_fast_symlink(inode) else source.read_file(inode)
                cino = self.dst.make_symlink(target, uid, gid, None, dst_ino)
                entries.append((name, cino, 7)); self.stats['links'] += 1
            else:
                ft_of = {stat.S_IFCHR: 3, stat.S_IFBLK: 4, stat.S_IFIFO: 5, stat.S_IFSOCK: 6}
                cino = self.dst.make_node(mode, 0, uid, gid, None, dst_ino)
                entries.append((name, cino, ft_of.get(kind, 0))); self.stats['nodes'] += 1
        self.dst.finish_dir(dst_ino, dst_inode, dst_parent, entries)


def build(system, vendor, output, size_mib=4096):
    t0 = time.time()
    output = Path(output)
    if output.exists(): raise SystemExit(f'{output} exists')
    fat2ext4.convert(str(OUT / 'apps64.img'), str(output), size_mib=size_mib)
    sysfs = ext4lib.Ext4(str(system), base=0); venfs = ext4lib.Ext4(str(vendor), base=0)
    dst = ext4lib.Writer(str(output))
    copier = Copier(dst)
    aino, ainode = dst.begin_dir(ext4lib.ROOT_INO, 0o755, 0, 0)
    vendor_root = venfs.read_inode(ext4lib.ROOT_INO)
    copier.copy_dir(sysfs, ext4lib.ROOT_INO, aino, ainode, ext4lib.ROOT_INO,
                    overrides={b'vendor': (venfs, ext4lib.ROOT_INO)}, skip=(b'lost+found',))
    dst.add_entry(ext4lib.ROOT_INO, b'android', aino, 2)
    root = dst.read_inode(ext4lib.ROOT_INO); root.links += 1; dst.write_inode(ext4lib.ROOT_INO, root)
    dst.put_bytes(WAYDROID_PROP, 'android/vendor/waydroid.prop', 0o644, 0, 0)
    patch(dst)
    dst.close(backups=True)
    s = copier.stats
    print(f'[android_image] {output}: {s["files"]} files ({s["bytes"] >> 20} MiB), {s["dirs"]} dirs, {s["links"]} symlinks, '
          f'{s["nodes"]} nodes in {time.time() - t0:.0f} s', flush=True)
    errors, _, checker = ext4lib.check_image(str(output)); checker.fs.f.close()
    if errors:
        print('\n'.join(errors[:40])); raise SystemExit('android_image: the image failed the ext4 consistency check')
    print('[android_image] ext4 check clean', flush=True)


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('system'); ap.add_argument('vendor'); ap.add_argument('output')
    ap.add_argument('--size-mib', type=int, default=4096)
    a = ap.parse_args()
    build(a.system, a.vendor, a.output, a.size_mib)
