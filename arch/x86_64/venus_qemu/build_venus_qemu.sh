#!/bin/bash
# The QEMU that `build.py desktop --vulkan` needs: QEMU 11 + virglrenderer with Venus (Vulkan on the host's GPU) for
# Windows hosts, built from the WINQ-EMU forks' published source at pinned commits, plus qemu_hidden.patch and
# qemu_surface_refresh.patch (README.md says what they are for).
#
#   In an MSYS2 UCRT64 shell (https://www.msys2.org; MSYSTEM=UCRT64):
#     bash build_venus_qemu.sh WORKDIR [deps|sources|virgl|qemu|package|all]        (default: all, about 40 minutes)
#   Result: WORKDIR/qemu (qemu-system-x86_64.exe with its DLLs, share/ with the firmware; about 115 MB). Then:
#     python -I arch/x86_64/nexus_paths.py set NEXUS_QEMU_VENUS <WORKDIR as a Windows path>\qemu\qemu-system-x86_64.exe
#
# virglrenderer is installed into the MSYS2 prefix (/ucrt64), where QEMU's configure finds it. WORKDIR needs about 3 GB.
set -e
[ -n "$1" ] || { echo "usage: build_venus_qemu.sh WORKDIR [deps|sources|virgl|qemu|package|all]"; exit 64; }
V=$(cd "$1" 2>/dev/null && pwd) || { mkdir -p "$1"; V=$(cd "$1" && pwd); }
HERE=$(cd "$(dirname "$0")" && pwd)
step=${2:-all}
QEMU_URL=https://github.com/cmspam/winq-emu-qemu.git;                   QEMU_COMMIT=596dd7dd79870ff9eedc260cc7c800243da0ee16     # v11.0.0-27
VIRGL_URL=https://github.com/cmspam/winq-emu-virglrenderer.git;         VIRGL_COMMIT=e80354b8f5a0dedc62374b905a181874682659cc    # tag alpha10 (1.3.0-64)
echo "MSYSTEM=$MSYSTEM $(date +%H:%M:%S) step=$step work=$V"
[ "$MSYSTEM" = UCRT64 ] || { echo "not the UCRT64 environment"; exit 2; }
if [ "$step" = deps ] || [ "$step" = all ]; then
    pacman -S --noconfirm --needed mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-meson mingw-w64-ucrt-x86_64-ninja \
        mingw-w64-ucrt-x86_64-pkg-config mingw-w64-ucrt-x86_64-glib2 mingw-w64-ucrt-x86_64-pixman mingw-w64-ucrt-x86_64-SDL2 \
        mingw-w64-ucrt-x86_64-libepoxy mingw-w64-ucrt-x86_64-python mingw-w64-ucrt-x86_64-python-yaml mingw-w64-ucrt-x86_64-dtc \
        mingw-w64-ucrt-x86_64-zstd mingw-w64-ucrt-x86_64-libslirp mingw-w64-ucrt-x86_64-vulkan-headers \
        mingw-w64-ucrt-x86_64-vulkan-loader git diffutils 2>&1 | tail -5
    echo "DEPS OK $(date +%H:%M:%S)"
fi
if [ "$step" = sources ] || [ "$step" = all ]; then
    mkdir -p $V/src; git config --global --add safe.directory '*'
    [ -d $V/src/winq-emu-qemu/.git ] || git clone $QEMU_URL $V/src/winq-emu-qemu
    [ -d $V/src/winq-emu-virglrenderer/.git ] || git clone $VIRGL_URL $V/src/winq-emu-virglrenderer
    for pair in "winq-emu-qemu $QEMU_COMMIT" "winq-emu-virglrenderer $VIRGL_COMMIT"; do
        set -- $pair; git -C $V/src/$1 config core.autocrlf false
        git -C $V/src/$1 cat-file -e $2^{commit} 2>/dev/null || git -C $V/src/$1 fetch origin
        git -C $V/src/$1 checkout -f $2 2>&1 | tail -1
        [ "$(git -C $V/src/$1 rev-parse HEAD)" = "$2" ] || { echo "$1 is not at $2"; exit 3; }
    done
    echo "SOURCES OK $(date +%H:%M:%S)"
fi
if [ "$step" = virgl ] || [ "$step" = all ]; then
    cd $V/src/winq-emu-virglrenderer
    rm -rf builddir
    meson setup builddir --prefix=/ucrt64 -Dvenus=true -Dvideo=true -Dtests=false 2>&1 | tail -25
    ninja -C builddir 2>&1 | tail -5
    ninja -C builddir install 2>&1 | tail -3
    echo "VIRGL OK $(date +%H:%M:%S)"
fi
if [ "$step" = qemu ] || [ "$step" = all ]; then
    cd $V/src/winq-emu-qemu
    git checkout -f $QEMU_COMMIT 2>&1 | tail -1
    git apply $HERE/qemu_hidden.patch && echo 'applied qemu_hidden.patch (QEMU_SDL_HIDDEN: the window is created hidden)'
    git apply $HERE/qemu_surface_refresh.patch && echo 'applied qemu_surface_refresh.patch (the BIOS and boot loader picture is updated every 30 ms, not every 1 ms)'
    mkdir -p build && cd build
    ../configure --target-list=x86_64-softmmu --prefix=/ucrt64 --enable-whpx --enable-opengl --enable-virglrenderer --enable-slirp \
        --disable-docs --disable-plugins 2>&1 | tail -40
    ninja 2>&1 | tail -8
    echo "QEMU OK $(date +%H:%M:%S)"
fi
if [ "$step" = package ] || [ "$step" = all ]; then
    # A folder that runs without MSYS2: the executables, every DLL they need from /ucrt64, and share/ (firmware and
    # keymaps: a Windows QEMU looks for them in the share folder next to its executable; `-L help` prints the places).
    D=$V/qemu; B=$D; rm -rf $D; mkdir -p $D/share
    cp $V/src/winq-emu-qemu/build/qemu-system-x86_64.exe $V/src/winq-emu-qemu/build/qemu-img.exe $B/
    for round in 1 2 3 4; do
        for f in $B/*.exe $B/*.dll; do ldd "$f" 2>/dev/null | grep -i ' /ucrt64/' | awk '{print $3}'; done | sort -u | while read lib; do [ -f "$B/$(basename $lib)" ] || cp "$lib" $B/; done
    done
    S=$(find $V/src/winq-emu-qemu/build/qemu-bundle -type d -name share | head -1)
    for f in $S/*; do
        case "$(basename $f)" in edk2-aarch64*|edk2-arm*|edk2-riscv*|edk2-loongarch*|s390*|*ppc*|*sparc*|openbios*|opensbi*|u-boot*|skiboot*|slof*|hppa*|palcode*|npcm*|petalogix*|bamboo*|canyonlands*|QEMU,*|vof*|dtb|icons|applications|descriptors) continue;; esac
        cp -rL "$f" $D/share/
    done
    cp $V/src/winq-emu-qemu/COPYING $V/src/winq-emu-qemu/LICENSE $D/ 2>/dev/null || true
    cp $V/src/winq-emu-virglrenderer/COPYING $D/COPYING.virglrenderer 2>/dev/null || true
    cp $HERE/qemu_hidden.patch $HERE/qemu_surface_refresh.patch $D/
    { echo "QEMU with Venus (Vulkan on the host GPU) for Windows hosts, built from source for NexusOS's build.py desktop --vulkan."
      echo "qemu:          $QEMU_URL at $(git -C $V/src/winq-emu-qemu rev-parse HEAD) + qemu_hidden.patch + qemu_surface_refresh.patch (this folder)"
      echo "virglrenderer: $VIRGL_URL at $(git -C $V/src/winq-emu-virglrenderer rev-parse HEAD)"
      echo "built $(date +%Y-%m-%d) in MSYS2 UCRT64 with $(gcc --version | head -1); the DLLs are MSYS2's packages."
      echo "Licences: QEMU GPL-2.0 (COPYING, LICENSE), virglrenderer MIT (COPYING.virglrenderer)."; } > $D/README.txt
    $B/qemu-system-x86_64.exe --version | head -1
    $B/qemu-system-x86_64.exe -L help | head -3
    [ -f $D/share/bios-256k.bin ] || { echo 'no firmware in share'; exit 4; }
    echo "$(ls $B/*.dll | wc -l) DLLs, $(ls $D/share | wc -l) entries in share, $(du -sh $D | cut -f1)"
    echo "PACKAGE OK $(date +%H:%M:%S)"
fi
echo "BUILD_VENUS_QEMU DONE $step $(date +%H:%M:%S)"
