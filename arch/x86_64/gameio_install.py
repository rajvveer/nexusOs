#!/usr/bin/env python3
"""Windows games on NexusOS, the io side (sound, input, controllers): what a desktop disk needs beside Wine.

    python -I arch/x86_64/gameio_install.py lock                               # pins the Debian build inputs (gameio-lock.json)
    python -I arch/x86_64/gameio_install.py build [--cache DIR] [--work DIR]    # -> out/gameio/ (+ gameio-build.json)
    python -I arch/x86_64/gameio_install.py install DISK.img [--only sdl,wineinf,winealsa] [--i-am-the-lead]
                                                                               # idempotent; prints the bytes it adds
    python -I arch/x86_64/gameio_install.py uninstall DISK.img [--i-am-the-lead]
    python -I arch/x86_64/gameio_install.py status DISK.img

What it puts on a FAT32 desktop disk that has Wine (wine_install.py), each file recorded with size + SHA-256 in
/nexus/gameio-installed.json:
  usr/lib/x86_64-linux-gnu/libSDL2-2.0.so.0   SDL 2.32.10 built here from the pinned official source release
      (gameio-lock.json: URL + size + SHA-256; zlib licence) with the tree's zig for x86_64-linux-gnu (glibc 2.36):
      joystick, game controller and haptic subsystems on evdev, no audio, no real video driver (dummy), no udev, no
      HIDAPI; NEEDED libc + libm only. Wine's winebus.so (Debian's build) loads it by this name for every game
      controller: XInput, DirectInput and Windows.Gaming.Input all read winebus. Debian's own libsdl2 is sdl2-compat on
      SDL3 with a long dependency list; this one file is 1.1 MiB.
      Controllers are found without udev: SDL rescans /dev/input when the folder's time changes and watches it with
      inotify (the kernel provides both for hot-plugged nodes, hwnode.c).
  usr/share/licenses/SDL2.txt                 SDL's LICENSE.txt
  usr/share/wine/wine.inf                     Debian's file (kept beside it as wine.inf.debian) plus one registry line:
      "DisableHidraw" = 1 for the winebus service (HKLM, System, CurrentControlSet, Services, winebus). Wine reads DualShock 4 / DualSense pads (and
      some flight sticks) only through /dev/hidraw*, which NexusOS does not have, and ignores what SDL reports for
      them; with this default every controller comes through SDL. wine.inf is how Wine sets prefix defaults: a new
      prefix gets the value when it is created, an existing one at its next start (Wine updates a prefix whose
      wine.inf changed: one "updating" pause of some seconds). Only Debian's wine.inf of the pinned libwine package
      (wine-lock.json) is replaced.
  usr/lib/x86_64-linux-gnu/wine/x86_64-unix/winealsa.so   Wine 10.0's ALSA driver built here from the pinned upstream
      source with one change (PATCH_ALSA; Debian's file is kept as winealsa.so.debian): it keeps at most a target
      amount of audio queued in the kernel (default 60 ms, NEXUS_WINE_AUDIO_MS=N in the environment changes it). The
      NexusOS PCM gives every client at least 8192 frames (171 ms) of buffer - a floor that protects Chrome from
      stalls - and Wine's driver fills whatever buffer it gets, so a game's sound came about a quarter of a second
      late. The headers come from Debian's libwine-dev (same version as the installed libwine) and libasound2-dev,
      both pinned in gameio-lock.json from the Packages indices wine-lock.json pins (fetched by their SHA-256 from
      snapshot.debian.org, so the trust chain is the gpgv-verified InRelease of that lock); it links against the
      ntdll.so of the pinned libwine package and the disk's libasound.so.2. LGPL-2.1+: PATCH_ALSA is the source change.
The patched Wine Wayland driver (pointer lock for SetCursorPos / raw-input mouselook, foreground handling) is part of
out/winewayland.so: `python -I arch/x86_64/winewayland_build.py build` + `install DISK` (shared with the graphics side).
The launcher part (QEMU's active mouse follows the pointer lock) is arch/x86_64/launcher_input.py in build.py.

Space and time on a disk: 1.4 MiB of files. The new wine.inf makes Wine refresh an existing prefix at its next start
(as after any Wine package update): about a minute, and the prefix files are rewritten in place - on FAT32 a prefix is
about 1.2 GiB, so a disk that is nearly full should get `--only sdl,winealsa` first (controllers except the Sony pads,
sound) and wine.inf when there is room for that rewrite.

install refuses the launcher's installed desktop disk (<tree>/arch/x86_64/out/desktop64.img: the user's data) unless
--i-am-the-lead is given; it replaces only files that are absent, its own, or recorded by an earlier install, and
uninstall removes exactly the files whose content it installed.
"""
from pathlib import Path, PurePosixPath
import argparse
import hashlib
import importlib.util
import io
import json
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
OUT = HERE / 'out'
BUILD = OUT / 'gameio'
LOCK = HERE / 'gameio-lock.json'
RECORD = 'nexus/gameio-installed.json'
SDL_GUEST = 'usr/lib/x86_64-linux-gnu/libSDL2-2.0.so.0'
SDL_FOLDERS = ['.', 'atomic', 'cpuinfo', 'events', 'file', 'haptic', 'haptic/linux', 'joystick', 'joystick/linux', 'joystick/virtual', 'joystick/hidapi', 'joystick/steam',
               'hidapi', 'loadso/dlopen', 'sensor', 'sensor/dummy', 'stdlib', 'thread', 'thread/pthread', 'timer', 'timer/unix', 'core/unix', 'video', 'video/dummy',
               'video/yuv2rgb', 'render', 'render/software']
SDL_CORE_LINUX = ['SDL_evdev_capabilities.c', 'SDL_threadprio.c', 'SDL_sandbox.c', 'SDL_evdev.c', 'SDL_evdev_kbd.c']
SDL_HAVE = '''ALLOCA_H CTYPE_H FLOAT_H ICONV_H INTTYPES_H LIMITS_H MALLOC_H MATH_H MEMORY_H SIGNAL_H STDARG_H STDDEF_H STDINT_H STDIO_H STDLIB_H STRINGS_H STRING_H SYS_TYPES_H
WCHAR_H LINUX_INPUT_H DLOPEN MALLOC CALLOC REALLOC FREE ALLOCA GETENV SETENV PUTENV UNSETENV QSORT BSEARCH ABS BCOPY MEMSET MEMCPY MEMMOVE MEMCMP WCSLEN WCSDUP WCSSTR WCSCMP
WCSNCMP WCSCASECMP WCSNCASECMP STRLEN INDEX RINDEX STRCHR STRRCHR STRSTR STRTOK_R STRTOL STRTOUL STRTOLL STRTOULL STRTOD ATOI ATOF STRCMP STRNCMP STRCASECMP STRNCASECMP
STRCASESTR SSCANF VSSCANF VSNPRINTF M_PI ACOS ACOSF ASIN ASINF ATAN ATANF ATAN2 ATAN2F CEIL CEILF COPYSIGN COPYSIGNF COS COSF EXP EXPF FABS FABSF FLOOR FLOORF FMOD FMODF LOG
LOGF LOG10 LOG10F LROUND LROUNDF POW POWF ROUND ROUNDF SCALBN SCALBNF SIN SINF SQRT SQRTF TAN TANF TRUNC TRUNCF FOPEN64 FSEEKO FSEEKO64 SIGACTION SA_SIGACTION SETJMP
NANOSLEEP SYSCONF CLOCK_GETTIME GETPAGESIZE MPROTECT ICONV PTHREAD_SETNAME_NP SEM_TIMEDWAIT GETAUXVAL POLL _EXIT INOTIFY_INIT INOTIFY_INIT1 INOTIFY'''.split()
SDL_CONFIG = ('/* NexusOS (arch/x86_64/gameio_install.py): SDL2 for Wine\'s winebus.so - joysticks, game controllers and force\n'
              ' * feedback through evdev; no audio, a dummy video driver only, no udev (inotify + folder time), no HIDAPI. */\n'
              '#ifndef SDL_config_h_\n#define SDL_config_h_\n#include "SDL_platform.h"\n#define SIZEOF_VOIDP 8\n#define HAVE_GCC_ATOMICS 1\n#define HAVE_LIBC 1\n#define STDC_HEADERS 1\n'
              + ''.join('#define HAVE_%s 1\n' % name for name in SDL_HAVE) +
              ''.join('#define %s 1\n' % name for name in ('SDL_AUDIO_DISABLED', 'SDL_POWER_DISABLED', 'SDL_FILESYSTEM_DISABLED', 'SDL_HIDAPI_DISABLED', 'SDL_LOCALE_DISABLED',
                                                           'SDL_MISC_DISABLED', 'SDL_SENSOR_DUMMY', 'SDL_JOYSTICK_LINUX', 'SDL_JOYSTICK_VIRTUAL', 'SDL_HAPTIC_LINUX', 'SDL_INPUT_LINUXEV',
                                                           'SDL_LOADSO_DLOPEN', 'SDL_THREAD_PTHREAD', 'SDL_THREAD_PTHREAD_RECURSIVE_MUTEX', 'SDL_TIMER_UNIX', 'SDL_VIDEO_DRIVER_DUMMY'))
              + '#endif\n')
# SDL refuses -DSDL_DYNAMIC_API=0 ("you have to edit this file to force this off"): this is that edit, on the build copy.
DYNAPI_OLD = '#ifndef SDL_DYNAMIC_API\n#define SDL_DYNAMIC_API 1\n#endif'
DYNAPI_NEW = '#ifndef SDL_DYNAMIC_API\n#define SDL_DYNAMIC_API 0   /* NexusOS: one fixed library, no API redirection */\n#endif'
# what winebus.so (Wine 10.0 dlls/winebus.sys/bus_sdl.c) looks up with dlsym: the build must export every one
WINEBUS_SYMBOLS = '''SDL_GetError SDL_Init SDL_JoystickClose SDL_JoystickEventState SDL_JoystickGetGUID SDL_JoystickGetGUIDString SDL_JoystickInstanceID SDL_JoystickName
SDL_JoystickNumAxes SDL_JoystickOpen SDL_WaitEventTimeout SDL_JoystickNumButtons SDL_JoystickNumBalls SDL_JoystickNumHats SDL_JoystickGetAxis SDL_JoystickGetHat
SDL_IsGameController SDL_GameControllerClose SDL_GameControllerGetAxis SDL_GameControllerGetButton SDL_GameControllerName SDL_GameControllerOpen SDL_GameControllerEventState
SDL_HapticClose SDL_HapticDestroyEffect SDL_HapticGetEffectStatus SDL_HapticNewEffect SDL_HapticOpenFromJoystick SDL_HapticPause SDL_HapticQuery SDL_HapticRumbleInit
SDL_HapticRumblePlay SDL_HapticRumbleStop SDL_HapticRumbleSupported SDL_HapticRunEffect SDL_HapticSetGain SDL_HapticSetAutocenter SDL_HapticStopAll SDL_HapticStopEffect
SDL_HapticUnpause SDL_HapticUpdateEffect SDL_JoystickIsHaptic SDL_GameControllerAddMapping SDL_RegisterEvents SDL_PushEvent SDL_GetTicks SDL_JoystickRumble
SDL_JoystickRumbleTriggers SDL_JoystickGetProduct SDL_JoystickGetProductVersion SDL_JoystickGetVendor SDL_JoystickGetType SDL_JoystickGetSerial'''.split()


ALSA_GUEST = 'usr/lib/x86_64-linux-gnu/wine/x86_64-unix/winealsa.so'
PATCH_ALSA = [   # (file, old, new): exact substitutions on Wine 10.0's dlls/winealsa.drv
    ('alsa.c', '''    snd_pcm_uframes_t alsa_bufsize_frames, alsa_period_frames, safe_rewind_frames;''',
     '''    snd_pcm_uframes_t alsa_bufsize_frames, alsa_period_frames, safe_rewind_frames;
    snd_pcm_uframes_t target_frames;   /* NexusOS: the most that is kept queued in ALSA (0: the whole buffer) */'''),
    ('alsa.c', '''        WARN("Unable to get buffer size: %d (%s)\\n", err, snd_strerror(err));
        params->result = AUDCLNT_E_ENDPOINT_CREATE_FAILED;
        goto exit;
    }
''', '''        WARN("Unable to get buffer size: %d (%s)\\n", err, snd_strerror(err));
        params->result = AUDCLNT_E_ENDPOINT_CREATE_FAILED;
        goto exit;
    }

    /* NexusOS: this driver asks for a buffer of 4 periods (40 ms) and then keeps the buffer it got full. The NexusOS
     * PCM never gives less than 8192 frames (171 ms: its floor against stalled clients), which made that the output
     * latency. Render streams keep a target queued instead: 60 ms, or NEXUS_WINE_AUDIO_MS from the environment (at
     * least 3 periods), when the buffer is larger than that. */
    stream->target_frames = 0;
    if(params->flow == eRender){
        const char *env = getenv("NEXUS_WINE_AUDIO_MS");
        unsigned int ms = env ? atoi(env) : 60;
        snd_pcm_uframes_t target = muldiv(params->fmt->nSamplesPerSec, ms, 1000);

        if(target < stream->mmdev_period_frames * 3) target = stream->mmdev_period_frames * 3;
        if(target < stream->alsa_bufsize_frames) stream->target_frames = target;
    }
'''),
    ('alsa.c', '''    TRACE("avail: %ld\\n", avail);

    /* Add a lead-in when starting with too few frames to ensure''',
     '''    if(stream->target_frames){   /* NexusOS: the buffer counts as target_frames long (see alsa_create_stream) */
        snd_pcm_uframes_t queued = avail < stream->alsa_bufsize_frames ? stream->alsa_bufsize_frames - avail : 0;

        avail = queued >= stream->target_frames ? 0 : stream->target_frames - queued;
    }

    TRACE("avail: %ld\\n", avail);

    /* Add a lead-in when starting with too few frames to ensure'''),
]


class InstallError(Exception): pass


def log(*args): print('[gameio]', *args, flush=True)
def sha256(data): return hashlib.sha256(data).hexdigest()


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


def lock(): return json.loads(LOCK.read_text(encoding='utf-8'))


def fetch_pinned(entry, cache):
    """The pinned file (cache, else its official URL): size and SHA-256 are checked either way."""
    path = cache / PurePosixPath(entry['url']).name
    if path.is_file() and path.stat().st_size == entry['bytes'] and sha256(path.read_bytes()) == entry['sha256']: return path
    if not entry['url'].startswith(entry['origin']): raise InstallError('download origin not allowed: ' + entry['url'])
    log('downloading', entry['url'])
    with urllib.request.urlopen(entry['url'], timeout=300) as response:
        if not response.geturl().startswith(('https://github.com/', 'https://objects.githubusercontent.com/', 'https://release-assets.githubusercontent.com/')):
            raise InstallError('redirected off GitHub: ' + response.geturl())
        data = response.read(entry['bytes'] + 1)
    if len(data) != entry['bytes'] or sha256(data) != entry['sha256']: raise InstallError('verification failed for ' + entry['url'])
    cache.mkdir(parents=True, exist_ok=True); path.write_bytes(data); return path


def safe_extract(archive, prefix, target):
    """Regular files below `prefix` of a tar into target (no links, no path leaving target)."""
    base = target.resolve()
    for member in archive:
        name = PurePosixPath(member.name)
        if not member.isfile() or name.is_absolute() or '..' in name.parts or not member.name.startswith(prefix): continue
        out = (target / PurePosixPath(member.name[len(prefix):])).resolve()
        if base not in out.parents: raise InstallError('unsafe path in the archive: ' + member.name)
        out.parent.mkdir(parents=True, exist_ok=True); out.write_bytes(archive.extractfile(member).read())


def build_sdl(cache, work):
    compiler = module('gameio_build', HERE / 'build.py'); entry = lock()['sdl2']
    tarball = fetch_pinned(entry, cache); top = 'SDL2-%s/' % entry['version']
    if work.exists(): shutil.rmtree(work)
    work.mkdir(parents=True)
    with tarfile.open(tarball) as archive: safe_extract(archive, top, work / 'sdl')
    src = work / 'sdl/src'; include = work / 'sdl/include'
    (include / 'SDL_config.h').write_text(SDL_CONFIG, newline='\n')
    dynapi = src / 'dynapi/SDL_dynapi.h'; text = dynapi.read_text(encoding='utf-8')
    if text.count(DYNAPI_OLD) != 1: raise InstallError('SDL_dynapi.h: the SDL_DYNAMIC_API default is not where it was in ' + entry['version'])
    dynapi.write_text(text.replace(DYNAPI_OLD, DYNAPI_NEW), encoding='utf-8', newline='\n')
    sources = [f for d in SDL_FOLDERS for f in sorted((src / d).glob('*.c'))] + [src / 'core/linux' / n for n in SDL_CORE_LINUX]
    BUILD.mkdir(parents=True, exist_ok=True); target = BUILD / 'libSDL2-2.0.so.0'
    compiler.run(compiler.compiler(), 'cc', '-target', 'x86_64-linux-gnu.2.36', '-O2', '-g0', '-fPIC', '-shared', '-fvisibility=hidden', '-D_GNU_SOURCE', '-D_REENTRANT', '-w',
                 '-I', include, '-I', src, *sources, '-Wl,-soname,libSDL2-2.0.so.0', '-Wl,-z,defs', '-lm', '-o', target)
    readelf = ROOT / 'tools/i686-elf/bin/i686-elf-readelf.exe'
    needed = sorted(set(__import__('re').findall(r'Shared library: \[(.*?)\]', subprocess.check_output([str(readelf), '-d', str(target)], text=True))))
    symbols = set(__import__('re').findall(r'\s(?:FUNC)\s+GLOBAL\s+DEFAULT\s+\d+\s+(\S+)', subprocess.check_output([str(readelf), '--dyn-syms', '-W', str(target)], text=True)))
    if set(needed) - {'libc.so.6', 'libm.so.6', 'libdl.so.2', 'libpthread.so.0'}: raise InstallError('unexpected NEEDED %r' % needed)
    missing = [s for s in WINEBUS_SYMBOLS if s not in symbols]
    if missing: raise InstallError('the SDL build does not export what winebus.so needs: %s' % ' '.join(missing))
    licence = BUILD / 'SDL2-LICENSE.txt'; licence.write_bytes((work / 'sdl/LICENSE.txt').read_bytes())
    log('BUILD libSDL2-2.0.so.0 %d bytes; NEEDED %s; %d functions exported' % (target.stat().st_size, ', '.join(needed), len(symbols)))
    return {SDL_GUEST: target, 'usr/share/licenses/SDL2.txt': licence}, {'sdl2': {'version': entry['version'], 'source_sha256': entry['sha256'], 'needed': needed, 'functions': len(symbols)}}


INF_GUEST = 'usr/share/wine/wine.inf'
INF_ANCHOR = '[Misc]\n'
INF_LINES = ('; NexusOS (arch/x86_64/gameio_install.py): no /dev/hidraw* here - every game controller comes through SDL\n'
             'HKLM,System\\CurrentControlSet\\Services\\winebus,"DisableHidraw",0x10001,1\n'
             '; NexusOS: wined3d runs its commands in the calling thread. With the command-stream thread DirectDraw waits for\n'
             '; that thread after every Blt (hundreds a frame in a 2D game), and each hand-over through the Wine server takes\n'
             '; about 0.6 ms in the VM: Cave Story ran at 3-16 frames a second, 50 without it. Direct3D 9/11 scenes lose at\n'
             '; most a fifth (measured). Not overwritten when set: "csmt"=dword:1 here or under AppDefaults\\\\GAME.exe\\\\Direct3D\n'
             'HKCU,Software\\Wine\\Direct3D,"csmt",0x10003,0\n'
             '; NexusOS: the usual Windows font names, answered by the fonts this system has (fonts-liberation, fonts-dejavu,\n'
             '; Wine\'s Tahoma). A DirectWrite program gets no font at all for a family that is not installed, and on Windows\n'
             '; the CSS generic families are such names (sans-serif = Arial ...): the text of Chromium-based programs - the\n'
             '; Steam client, launchers - was invisible. GDI and DirectWrite both read these. Not overwritten when set.\n'
             'HKCU,Software\\Wine\\Fonts\\Replacements,"Arial",2,"Liberation Sans"\n'
             'HKCU,Software\\Wine\\Fonts\\Replacements,"Helvetica",2,"Liberation Sans"\n'
             'HKCU,Software\\Wine\\Fonts\\Replacements,"Microsoft Sans Serif",2,"Liberation Sans"\n'
             'HKCU,Software\\Wine\\Fonts\\Replacements,"Calibri",2,"Liberation Sans"\n'
             'HKCU,Software\\Wine\\Fonts\\Replacements,"Segoe UI",2,"Tahoma"\n'
             'HKCU,Software\\Wine\\Fonts\\Replacements,"Verdana",2,"DejaVu Sans"\n'
             'HKCU,Software\\Wine\\Fonts\\Replacements,"Trebuchet MS",2,"DejaVu Sans"\n'
             'HKCU,Software\\Wine\\Fonts\\Replacements,"Times New Roman",2,"Liberation Serif"\n'
             'HKCU,Software\\Wine\\Fonts\\Replacements,"Georgia",2,"DejaVu Serif"\n'
             'HKCU,Software\\Wine\\Fonts\\Replacements,"Cambria",2,"Liberation Serif"\n'
             'HKCU,Software\\Wine\\Fonts\\Replacements,"Courier New",2,"Liberation Mono"\n'
             'HKCU,Software\\Wine\\Fonts\\Replacements,"Consolas",2,"Liberation Mono"\n'
             'HKCU,Software\\Wine\\Fonts\\Replacements,"Lucida Console",2,"DejaVu Sans Mono"\n')


def build_wineinf(wine_cache):
    """out/gameio/wine.inf: the wine.inf of the pinned Debian libwine package with the winebus default added."""
    wi = module('gameio_wine_install', HERE / 'wine_install.py')
    entry = next(e for e in json.loads((HERE / 'wine-lock.json').read_text())['packages'] if e['name'] == 'libwine')
    deb = wi.fetch_package(entry, wine_cache); original = None
    with wi.ai.open_payload(entry, deb) as archive:
        for member in archive:
            if member.isfile() and wi.ai.safe_member(member.name) == INF_GUEST: original = archive.extractfile(member).read(); break
    if original is None: raise InstallError('no %s in %s' % (INF_GUEST, deb.name))
    text = original.decode('utf-8')
    if text.count(INF_ANCHOR) != 1 or 'DisableHidraw' in text: raise InstallError('wine.inf of libwine %s is not laid out as expected' % entry['version'])
    target = BUILD / 'wine.inf'; target.write_bytes(text.replace(INF_ANCHOR, INF_ANCHOR + INF_LINES).encode('utf-8'))
    log('BUILD wine.inf (libwine %s) + winebus DisableHidraw=1, Direct3D csmt=0, font replacements' % entry['version'])
    return {INF_GUEST: target}, {'wine_inf': {'libwine': entry['version'], 'debian_sha256': sha256(original), 'debian_bytes': len(original)}}


def make_lock():
    """gameio-lock.json "packages": libwine-dev (the version of the installed libwine) and libasound2-dev (the version of
    the disk's libasound2t64), looked up in the Packages.xz indices that wine-lock.json pins. Those indices were
    verified against Debian's signed InRelease when wine-lock.json was made; here each is fetched from
    snapshot.debian.org by its SHA-256 (by-hash) and must hash to exactly the pinned value."""
    wi = module('gameio_wine_install', HERE / 'wine_install.py'); wine_lock = json.loads((HERE / 'wine-lock.json').read_text())
    libwine = next(e for e in wine_lock['packages'] if e['name'] == 'libwine')
    wanted = (('libwine-dev', libwine['version'], ('sid',)), ('libasound2-dev', wine_lock['present_from_chrome_lock']['libasound2t64'], ('trixie', 'trixie-updates', 'trixie-security')))
    packages = []
    for name, version, suites in wanted:
        found = None
        for suite in suites:
            pinned = wine_lock['suites'][suite]; archive = 'debian-security' if suite == 'trixie-security' else 'debian'; index = None
            for hours in (6, 12, 24, 48, 96, 240):
                stamp = time.strftime('%Y%m%dT%H%M%SZ', time.gmtime(wi.release_time(pinned['date']) + hours * 3600))
                url = wi.SNAPSHOT + 'archive/%s/%s/dists/%s/main/binary-amd64/by-hash/SHA256/%s' % (archive, stamp, 'trixie-security' if suite == 'trixie-security' else suite, pinned['packages_xz_sha256'])
                try: data = wi.fetch_url(url, 1 << 27, (wi.SNAPSHOT,))
                except (OSError, ValueError, wi.InstallError): continue
                if sha256(data) == pinned['packages_xz_sha256']: index = data; break
            if index is None: log('  %s: the pinned index is not on snapshot.debian.org by its hash' % suite); continue
            for stanza in wi.parse_packages(wi.unxz(index).decode('utf-8')):
                if stanza.get('Package') == name and stanza.get('Architecture') == 'amd64' and stanza.get('Version') == version: found = (suite, pinned, stanza)
            if found: break
        if not found: raise InstallError('%s %s is in none of the indices wine-lock.json pins (%s)' % (name, version, ', '.join(suites)))
        suite, pinned, stanza = found; leaf = PurePosixPath(stanza['Filename']).name
        if not wi.POOL_PATH.fullmatch(stanza['Filename']): raise InstallError('bad Filename %r in the %s index' % (stanza['Filename'], suite))
        packages.append({'name': name, 'version': version, 'url': wi.MIRRORS[suite] + stanza['Filename'], 'sha256': stanza['SHA256'], 'bytes': int(stanza['Size']), 'kind': 'deb',
                         'suite': suite, 'index_sha256': pinned['packages_xz_sha256'], 'filename': 'debs/' + leaf,
                         'snapshot': wi.snapshot_lookup(name, version, leaf, int(stanza['Size'])), 'use': 'build only: C headers'})
        log('  %-16s %-22s %s %d bytes' % (name, version, suite, int(stanza['Size'])))
    data = lock(); data['packages'] = packages; data['generated'] = time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())
    LOCK.write_bytes((json.dumps(data, indent=1) + '\n').encode()); log('wrote', LOCK)


def build_winealsa(cache, work, wine_cache):
    """out/gameio/winealsa.so: dlls/winealsa.drv of the pinned Wine 10.0 source + PATCH_ALSA."""
    wi = module('gameio_wine_install', HERE / 'wine_install.py'); ai = wi.ai; ww = module('gameio_winewayland', HERE / 'winewayland_build.py')
    compiler = module('gameio_build', HERE / 'build.py'); pinned = {e['name']: e for e in lock().get('packages', [])}
    if not {'libwine-dev', 'libasound2-dev'} <= set(pinned): raise InstallError('gameio-lock.json pins no libwine-dev/libasound2-dev: run gameio_install.py lock')
    libwine = next(e for e in json.loads((HERE / 'wine-lock.json').read_text())['packages'] if e['name'] == 'libwine')
    if pinned['libwine-dev']['version'] != libwine['version']: raise InstallError('libwine-dev %s is pinned, libwine is %s: run gameio_install.py lock' % (pinned['libwine-dev']['version'], libwine['version']))
    drv = work / 'wine/dlls/winealsa.drv'; dev = work / 'dev'; libs = work / 'lib'; libs.mkdir(parents=True)
    with tarfile.open(ww.wine_tarball(wine_cache if (wine_cache / 'wine-10.0.tar.xz').is_file() else cache)) as archive:
        for member in archive:
            name = ai.safe_member(member.name)
            if member.isfile() and (name.startswith(('wine-10.0/dlls/winealsa.drv/', 'wine-10.0/include/wine/')) or name == 'wine-10.0/dlls/mmdevapi/unixlib.h'):   # include/wine: internal headers (list.h, unixlib.h) libwine-dev does not ship
                target = (work / 'wine').joinpath(*PurePosixPath(name).parts[1:]); target.parent.mkdir(parents=True, exist_ok=True); target.write_bytes(archive.extractfile(member).read())
    for name, prefixes in (('libwine-dev', ('usr/include/wine/',)), ('libasound2-dev', ('usr/include/alsa/', 'usr/include/sys/asoundlib.h'))):
        with ai.open_payload(pinned[name], wi.fetch_package(pinned[name], cache)) as archive:
            for member in archive:
                path = ai.safe_member(member.name)
                if member.isfile() and path.startswith(prefixes):
                    target = dev.joinpath(*PurePosixPath(path).parts); target.parent.mkdir(parents=True, exist_ok=True); target.write_bytes(archive.extractfile(member).read())
    with ai.open_payload(libwine, wi.fetch_package(libwine, wine_cache)) as archive:
        for member in archive:
            path = ai.safe_member(member.name); leaf = PurePosixPath(path).name
            if member.isfile() and '/x86_64-unix/' in path and leaf in ('ntdll.so', 'winealsa.so'): (libs / (leaf if leaf == 'ntdll.so' else 'winealsa.debian.so')).write_bytes(archive.extractfile(member).read())
    windows = next((d for d in (dev / 'usr/include/wine/wine/windows', dev / 'usr/include/wine/windows') if (d / 'windef.h').is_file()), None)
    if not windows or not (dev / 'usr/include/alsa/asoundlib.h').is_file() or not (libs / 'ntdll.so').is_file(): raise InstallError('the Debian packages lack the headers or libraries the build needs')
    (work / 'config').mkdir(); (work / 'config/config.h').write_text('/* NexusOS: nothing of configure is used by winealsa.so */\n#ifndef __WINE_CONFIG_H\n#define __WINE_CONFIG_H\n#define PACKAGE_VERSION "10.0"\n#endif\n', newline='\n')
    for name, old, new in PATCH_ALSA:
        path = drv / name; text = path.read_text(encoding='utf-8')
        if text.count(old) != 1: raise InstallError('patch anchor not found once in %s:\n%s' % (name, old[:160]))
        path.write_text(text.replace(old, new), encoding='utf-8', newline='\n')
    runtime = OUT / 'chrome-root/usr/lib/x86_64-linux-gnu'; asound = next(iter(sorted(runtime.glob('libasound.so.2*'))), None)
    if not asound: raise InstallError('no libasound.so.2 in out/chrome-root (the desktop runtime)')
    target = BUILD / 'winealsa.so'
    compiler.run(compiler.compiler(), 'cc', '-target', 'x86_64-linux-gnu.2.36', '-O2', '-g0', '-fPIC', '-shared', '-fasynchronous-unwind-tables', '-D__WINESRC__', '-DWINE_UNIX_LIB',
                 '-D_REENTRANT', '-DWINE_NO_LONG_TYPES', '-fno-strict-aliasing', '-Wno-attributes', '-Wno-pragma-pack', '-I', work / 'config', '-I', drv, '-I', windows, '-I', windows.parent,
                 '-I', windows.parent.parent, '-I', dev / 'usr/include', '-I', work / 'wine/include', drv / 'alsa.c', drv / 'alsamidi.c', libs / 'ntdll.so', asound, '-lm', '-o', target)
    readelf = ROOT / 'tools/i686-elf/bin/i686-elf-readelf.exe'; re = __import__('re')
    def needed(path): return sorted(set(re.findall(r'Shared library: \[(.*?)\]', subprocess.check_output([str(readelf), '-d', str(path)], text=True))))
    def exports(path): return sorted({m.group(1) for m in re.finditer(r'\s(?:FUNC|OBJECT)\s+GLOBAL\s+DEFAULT\s+\d+\s+(\S+)', subprocess.check_output([str(readelf), '--dyn-syms', '-W', str(path)], text=True))})
    ours, theirs = needed(target), needed(libs / 'winealsa.debian.so')
    if set(ours) - set(theirs) - {'libc.so.6', 'libm.so.6'}: raise InstallError('unexpected NEEDED %r (Debian: %r)' % (ours, theirs))
    lost = set(exports(libs / 'winealsa.debian.so')) - set(exports(target))
    if lost: raise InstallError('missing exports %r' % sorted(lost))
    log('BUILD winealsa.so %d bytes; NEEDED %s' % (target.stat().st_size, ', '.join(ours)))
    return {ALSA_GUEST: target}, {'winealsa': {'wine': '10.0', 'libwine': libwine['version'], 'debian_sha256': sha256((libs / 'winealsa.debian.so').read_bytes()), 'needed': ours,
                                               'patch_sha256': sha256(repr(PATCH_ALSA).encode())}}


def build(cache, work, wine_cache):
    files, info = build_sdl(cache, work)
    inf_files, inf_info = build_wineinf(wine_cache); files.update(inf_files); info.update(inf_info)
    alsa_files, alsa_info = build_winealsa(cache, work, wine_cache); files.update(alsa_files); info.update(alsa_info)
    info['files'] = {guest: {'host': host.name, 'bytes': host.stat().st_size, 'sha256': sha256(host.read_bytes())} for guest, host in files.items()}
    info['files'][INF_GUEST]['replaces_sha256'] = info['wine_inf']['debian_sha256']   # only Debian's file is replaced; it is kept as wine.inf.debian
    info['files'][ALSA_GUEST]['replaces_sha256'] = info['winealsa']['debian_sha256']    # likewise winealsa.so.debian
    info['built'] = time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())
    (BUILD / 'gameio-build.json').write_text(json.dumps(info, indent=1) + '\n')
    shutil.rmtree(work, ignore_errors=True)
    log('wrote', BUILD / 'gameio-build.json')


def built():
    """{guest path: (host path, sha256, bytes)} of out/gameio, checked against gameio-build.json."""
    record = BUILD / 'gameio-build.json'
    if not record.is_file(): raise InstallError('nothing built: run gameio_install.py build first')
    info = json.loads(record.read_text()); files = {}
    for guest, f in info['files'].items():
        host = BUILD / f['host']
        if not host.is_file() or host.stat().st_size != f['bytes'] or sha256(host.read_bytes()) != f['sha256']: raise InstallError('%s changed since it was built' % host)
        files[guest] = (host, f['sha256'], f['bytes'], f.get('replaces_sha256'))
    return files, info


# ------------------------------------------------------------------------------------------------ the disk (FAT32)
class Disk:
    def __init__(self, path, readonly=False):
        self.fatput = module('gameio_fatput', ROOT / 'userland/fatput.py'); self.fs = self.fatput.Fat32(str(path), readonly=readonly)
    def close(self): self.fs.close()
    def read(self, guest):
        """The file's bytes, or None when it is not there."""
        parts = guest.strip('/').split('/')
        try: directory = self.fs.lookup_dir(parts[:-1])
        except BaseException: return None
        found = self.fs.find_name(directory, parts[-1])
        if not found: return None
        r = found[2]; first = int.from_bytes(r[20:22], 'little') << 16 | int.from_bytes(r[26:28], 'little')
        return self.fs.read_chain(first, int.from_bytes(r[28:32], 'little'))
    def free(self): return sum(1 for c in range(2, self.fs.nclusters + 2) if self.fs.fat_get(c) == 0) * self.fs.cl_bytes


def guard(disk, lead):
    paths = module('gameio_nexus_paths', HERE / 'nexus_paths.py')
    if paths.is_user_disk(disk) and not lead:
        raise InstallError('refusing %s: that is the launcher\'s installed desktop disk with the user\'s data (the lead passes --i-am-the-lead)' % disk)
    if not Path(disk).is_file(): raise InstallError('no such disk image: %s' % disk)


def status(disk):
    d = Disk(disk, readonly=True)
    try:
        raw = d.read(RECORD); record = json.loads(raw) if raw else None; rows = []
        for guest, f in (record or {}).get('files', {}).items():
            data = d.read(guest); rows.append((guest, 'ok' if data is not None and sha256(data) == f['sha256'] else 'MISSING' if data is None else 'CHANGED', f['bytes']))
        has_wine = d.read('usr/lib/x86_64-linux-gnu/wine/x86_64-unix/winebus.so') is not None
        return record, rows, has_wine, d.free()
    finally: d.close()


COMPONENTS = {'sdl': (SDL_GUEST, 'usr/share/licenses/SDL2.txt'), 'wineinf': (INF_GUEST,), 'winealsa': (ALSA_GUEST,)}


def install(disk, lead=False, only=None):
    guard(disk, lead); files, info = built(); arguments = ['fatput', str(disk)]; done = []; kept = []
    unknown = set(only or ()) - set(COMPONENTS)
    if unknown: raise InstallError('unknown component(s) %s (known: %s)' % (', '.join(sorted(unknown)), ', '.join(COMPONENTS)))
    if only: files = {guest: f for guest, f in files.items() if any(guest in COMPONENTS[c] for c in only)}
    d = Disk(disk, readonly=True)
    try:
        raw = d.read(RECORD); old = json.loads(raw).get('files', {}) if raw else {}
        if d.read('usr/lib/x86_64-linux-gnu/wine/x86_64-unix/winebus.so') is None: raise InstallError('no Wine on this disk (wine_install.py first)')
        for guest, (host, digest, size, replaces) in files.items():
            current = d.read(guest)
            if current is not None and sha256(current) == digest: continue
            ours_before = current is not None and guest in old and sha256(current) == old[guest]['sha256']
            if replaces:      # a file of the Wine package: only that one, or an earlier build of ours, is replaced; the original stays beside it
                if current is None: raise InstallError('%s is not on this disk' % guest)
                if sha256(current) == replaces:
                    if d.read(guest + '.debian') is None:
                        backup = BUILD / (PurePosixPath(guest).name + '.debian'); backup.write_bytes(current); kept.append(backup); arguments += ['put', str(backup), guest + '.debian']
                elif not ours_before or d.read(guest + '.debian') is None or sha256(d.read(guest + '.debian')) != replaces:
                    raise InstallError('%s on the disk is neither the pinned Debian file nor a file this installer put there: not replaced' % guest)
            elif current is not None and not ours_before:
                raise InstallError('%s exists on the disk and is not a file this installer put there: not replaced' % guest)
            arguments += ['put', str(host), guest]; done.append(guest)
        before = d.free()
    finally: d.close()
    record = {'installer': 'gameio_install.py', 'installed': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()), 'sdl2': info.get('sdl2'), 'wine_inf': info.get('wine_inf'), 'winealsa': info.get('winealsa'),
              'files': dict(old, **{guest: dict({'sha256': digest, 'bytes': size}, **({'replaces_sha256': replaces, 'original': guest + '.debian'} if replaces else {}))
                                    for guest, (host, digest, size, replaces) in files.items()})}
    staged = BUILD / 'gameio-installed.json'; staged.write_text(json.dumps(record, indent=1) + '\n')
    arguments += ['put', str(staged), RECORD]
    if module('gameio_fatput_edit', ROOT / 'userland/fatput.py').edit(arguments) != 0: raise InstallError('fatput failed')
    for backup in kept: backup.unlink(missing_ok=True)
    d = Disk(disk, readonly=True)
    try: after = d.free()
    finally: d.close()
    log('installed %d file(s) on %s: %s' % (len(done), disk, ', '.join(done) or 'everything was there already'))
    log('disk space used by this install: %d bytes (%.2f MiB); the io parts are %d bytes of files' % (before - after, (before - after) / 2**20, sum(f[2] for f in files.values())))


def uninstall(disk, lead=False):
    guard(disk, lead); arguments = ['fatput', str(disk)]; restored = []; removed = []
    d = Disk(disk, readonly=True)
    try:
        raw = d.read(RECORD)
        if not raw: log('nothing of gameio_install.py is on', disk); return
        record = json.loads(raw); before = d.free()
        for guest, f in record.get('files', {}).items():
            data = d.read(guest)
            if data is None: continue
            if sha256(data) != f['sha256']: log('kept %s: it is not the file that was installed' % guest); continue
            if f.get('original'):
                original = d.read(f['original'])
                if original is None or sha256(original) != f.get('replaces_sha256'): log('kept %s: its original %s is missing or changed' % (guest, f['original'])); continue
                host = BUILD / (PurePosixPath(guest).name + '.restore'); BUILD.mkdir(parents=True, exist_ok=True); host.write_bytes(original); restored.append(host)
                arguments += ['put', str(host), guest, 'rm', f['original']]
            else: arguments += ['rm', guest]
            removed.append(guest)
    finally: d.close()
    arguments += ['rm', RECORD]
    if module('gameio_fatput_edit', ROOT / 'userland/fatput.py').edit(arguments) != 0: raise InstallError('fatput failed')
    for host in restored: host.unlink(missing_ok=True)
    d = Disk(disk, readonly=True)
    try: after = d.free()
    finally: d.close()
    log('removed or restored %d file(s) on %s (%s), %d bytes freed' % (len(removed), disk, ', '.join(removed), after - before))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('action', choices=('lock', 'build', 'install', 'uninstall', 'status')); ap.add_argument('disk', nargs='?')
    ap.add_argument('--cache', default=str(OUT / 'data/cache/gameio')); ap.add_argument('--work', default=str(OUT / 'gameio-work'))
    ap.add_argument('--wine-cache', default=None, help='where the pinned libwine .deb of wine-lock.json is cached (default: the Wine cache of nexus_paths)')
    ap.add_argument('--i-am-the-lead', action='store_true', help='allow the launcher\'s installed desktop disk')
    ap.add_argument('--only', default='', help='install: only these components (sdl, wineinf, winealsa; default all)')
    a = ap.parse_args(argv)
    try:
        if a.action == 'lock': make_lock(); return 0
        if a.action == 'build':
            wine_cache = Path(a.wine_cache).resolve() if a.wine_cache else module('gameio_nexus_paths_cache', HERE / 'nexus_paths.py').cache('wine')
            build(Path(a.cache).resolve(), Path(a.work).resolve(), wine_cache); return 0
        if not a.disk: ap.error(a.action + ' needs the disk image')
        disk = Path(a.disk).resolve()
        if a.action == 'install': install(disk, a.i_am_the_lead, [c for c in a.only.split(',') if c] if a.only else None)
        elif a.action == 'uninstall': uninstall(disk, a.i_am_the_lead)
        else:
            record, rows, has_wine, free = status(disk)
            log('disk %s: Wine %s, %.0f MiB free' % (disk, 'present' if has_wine else 'ABSENT', free / 2**20))
            if not record: log('gameio is not installed')
            else:
                log('installed', record.get('installed'), 'SDL', (record.get('sdl2') or {}).get('version'))
                for guest, state, size in rows: log('  %-8s %9d  %s' % (state, size, guest))
        return 0
    except InstallError as error:
        print('gameio_install: ' + str(error), file=sys.stderr); return 1


if __name__ == '__main__':
    sys.exit(main())
