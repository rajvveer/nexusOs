@echo off
REM ============================================================================
REM NexusOS â€” Windows Build Script
REM ============================================================================
REM Usage: build.bat [run|legacy|desktop [--gpu|--vulkan|--uefi|--legacy-devices]|vmware [--uefi]|clean|debug|apps|storage [MiB]|x64 [build|run|test|chrome|desktop|vmware]]
REM        build.bat games-disk create [--size 64G]^|info^|check     build.bat games add PATH...^|list^|remove NAME^|get NAME FOLDER
REM ============================================================================

REM build.bat fork [gui^|demo^|launch^|create^|checkpoint^|clone^|rollback^|export^|import^|card^|course^|list] --help
REM build.bat workspace create^|start^|run^|list^|status^|check^|checkpoint^|restore^|recover --help
REM build.bat preview [--build] [--graphics cpu^|virgl^|venus] [--project DIR]
REM build.bat backup create^|watch^|list^|verify^|restore^|sync --help
REM --- Toolchain paths (local tools directory) ---
set TOOLS_DIR=%~dp0tools
set NASM=%TOOLS_DIR%\nasm-2.16.01\nasm.exe
set CC=%TOOLS_DIR%\i686-elf\bin\i686-elf-gcc.exe
set LD=%TOOLS_DIR%\i686-elf\bin\i686-elf-ld.exe

REM --- Check for QEMU in standard locations ---
set QEMU=
if exist "C:\Program Files\qemu\qemu-system-i386.exe" set QEMU=C:\Program Files\qemu\qemu-system-i386.exe
if exist "%TOOLS_DIR%\qemu\qemu-system-i386.exe" set QEMU=%TOOLS_DIR%\qemu\qemu-system-i386.exe

REM --- Flags ---
set CFLAGS=-ffreestanding -m32 -nostdlib -nostdinc -fno-builtin -fno-stack-protector -nostartfiles -nodefaultlibs -fno-asynchronous-unwind-tables -Wall -Wextra -c
set LDFLAGS=-T linker.ld --oformat binary -nostdlib -Map kernel.map
set ASM_BIN=-f bin
set ASM_ELF=-f elf32

REM --- Handle arguments ---
if "%1"=="x64" goto build_x64
if "%1"=="clean" goto clean
if "%1"=="run" goto run_desktop
if "%1"=="legacy" goto build_and_run
if "%1"=="desktop" goto run_desktop
if "%1"=="hardware" goto run_games
if "%1"=="fork" goto run_games
if "%1"=="workspace" goto run_games
if "%1"=="containers" goto run_games
if "%1"=="preview" goto run_games
if "%1"=="backup" goto run_games
if "%1"=="games" goto run_games
if "%1"=="games-disk" goto run_games
if "%1"=="vmware" goto run_vmware
if "%1"=="debug" goto build_and_debug
if "%1"=="apps" goto build_apps
if "%1"=="storage" goto grow_storage

:build
echo.
echo ========================================
echo  NexusOS Build System
echo ========================================
echo.

REM --- Check tools exist ---
if not exist "%NASM%" (
    echo [ERROR] NASM not found at: %NASM%
    echo         Download from https://www.nasm.us/
    exit /b 1
)
if not exist "%CC%" (
    echo [ERROR] i686-elf-gcc not found at: %CC%
    echo         Download from https://github.com/lordmilko/i686-elf-tools
    exit /b 1
)
echo [OK] Tools found

REM --- Assemble bootloader ---
echo [BUILD] Stage 1 bootloader...
"%NASM%" %ASM_BIN% boot\boot.asm -o boot\boot.bin
if errorlevel 1 (echo [FAIL] boot.asm & exit /b 1)

echo [BUILD] Stage 2 bootloader...
"%NASM%" %ASM_BIN% boot\boot2.asm -o boot\boot2.bin
if errorlevel 1 (echo [FAIL] boot2.asm & exit /b 1)

REM --- Assemble kernel ASM files ---
echo [BUILD] Kernel assembly...
"%NASM%" %ASM_ELF% kernel\kernel_entry.asm -o kernel\kernel_entry.o
if errorlevel 1 (echo [FAIL] kernel_entry.asm & exit /b 1)

"%NASM%" %ASM_ELF% kernel\gdt_asm.asm -o kernel\gdt_asm.o
if errorlevel 1 (echo [FAIL] gdt_asm.asm & exit /b 1)

"%NASM%" %ASM_ELF% kernel\idt_asm.asm -o kernel\idt_asm.o
if errorlevel 1 (echo [FAIL] idt_asm.asm & exit /b 1)

"%NASM%" %ASM_ELF% kernel\isr_asm.asm -o kernel\isr_asm.o
if errorlevel 1 (echo [FAIL] isr_asm.asm & exit /b 1)

"%NASM%" %ASM_ELF% kernel\irq_asm.asm -o kernel\irq_asm.o
if errorlevel 1 (echo [FAIL] irq_asm.asm & exit /b 1)

"%NASM%" %ASM_ELF% kernel\switch.asm -o kernel\switch.o
if errorlevel 1 (echo [FAIL] switch.asm & exit /b 1)

REM --- Phase 55: kguard setjmp/longjmp + double-fault task entry ---
"%NASM%" %ASM_ELF% kernel\kguard_asm.asm -o kernel\kguard_asm.o
if errorlevel 1 (echo [FAIL] kguard_asm.asm & exit /b 1)

REM --- Compile C files ---
echo [BUILD] Kernel C files...
for %%f in (kernel\*.c) do (
    echo         %%f
    "%CC%" %CFLAGS% "%%f" -o "%%~dpnf.o"
    if errorlevel 1 (echo [FAIL] %%f & exit /b 1)
)

REM --- Aurora UI hot paths: per-pixel blending/compositing code at -O2 ---
REM     (the rest stays at -O0; these files are pure computation)
echo [BUILD] Optimizing graphics files (-O2)...
for %%f in (macui menubar dock spotlight appui framebuffer gfx font gui window webengine) do (
    "%CC%" %CFLAGS% -O2 "kernel\%%f.c" -o "kernel\%%f.o"
    if errorlevel 1 (echo [FAIL] kernel\%%f.c -O2 & exit /b 1)
)

REM --- Phase 57: crypto / TLS / X.509 / streaming HTTP at -O2 (2-3x smaller
REM     and far faster than -O0 under QEMU TCG; pure computation) ---
echo [BUILD] Optimizing network/crypto files (-O2)...
for %%f in (crypto bignum x509 tls netstream download) do (
    "%CC%" %CFLAGS% -O2 "kernel\%%f.c" -o "kernel\%%f.o"
    if errorlevel 1 (echo [FAIL] kernel\%%f.c -O2 & exit /b 1)
)
REM --- Phase 57 apps: syscall/terminal/FAT32 paths run for every byte a user
REM     program prints or reads; -Os keeps them small (the kernel cap is shared) ---
for %%f in (usys vt fat32 appstore_ui) do (
    "%CC%" %CFLAGS% -Os "kernel\%%f.c" -o "kernel\%%f.o"
    if errorlevel 1 (echo [FAIL] kernel\%%f.c -Os & exit /b 1)
)

REM --- Link kernel ---
echo [BUILD] Linking kernel...
"%LD%" %LDFLAGS% -o kernel.bin ^
    kernel\kernel_entry.o ^
    kernel\kernel.o ^
    kernel\vga.o ^
    kernel\gdt.o ^
    kernel\gdt_asm.o ^
    kernel\idt.o ^
    kernel\idt_asm.o ^
    kernel\isr_asm.o ^
    kernel\irq_asm.o ^
    kernel\pic.o ^
    kernel\keyboard.o ^
    kernel\memory.o ^
    kernel\paging.o ^
    kernel\heap.o ^
    kernel\vfs.o ^
    kernel\ramfs.o ^
    kernel\process.o ^
    kernel\scheduler.o ^
    kernel\switch.o ^
    kernel\uproc.o ^
    kernel\syscall.o ^
    kernel\usys.o ^
    kernel\vt.o ^
    kernel\appstore_ui.o ^
    kernel\rtc.o ^
    kernel\speaker.o ^
    kernel\editor.o ^
    kernel\snake.o ^
    kernel\mouse.o ^
    kernel\gui.o ^
    kernel\window.o ^
    kernel\desktop.o ^
    kernel\taskbar.o ^
    kernel\theme.o ^
    kernel\start_menu.o ^
    kernel\calculator.o ^
    kernel\filemgr.o ^
    kernel\sysmon.o ^
    kernel\login.o ^
    kernel\icons.o ^
    kernel\context_menu.o ^
    kernel\notify.o ^
    kernel\settings.o ^
    kernel\switcher.o ^
    kernel\screensaver.o ^
    kernel\lockscreen.o ^
    kernel\clipboard.o ^
    kernel\wallpaper.o ^
    kernel\wallpaper_img.o ^
    kernel\palette.o ^
    kernel\notepad.o ^
    kernel\taskmgr.o ^
    kernel\calendar.o ^
    kernel\music.o ^
    kernel\help.o ^
    kernel\widgets.o ^
    kernel\paint.o ^
    kernel\workspaces.o ^
    kernel\minesweeper.o ^
    kernel\recycle.o ^
    kernel\sysinfo.o ^
    kernel\todo.o ^
    kernel\clock.o ^
    kernel\pong.o ^
    kernel\power.o ^
    kernel\search.o ^
    kernel\tetris.o ^
    kernel\hexview.o ^
    kernel\contacts.o ^
    kernel\colorpick.o ^
    kernel\syslog.o ^
    kernel\notifcenter.o ^
    kernel\dock.o ^
    kernel\clipmgr.o ^
    kernel\shortcuts.o ^
    kernel\appui.o ^
    kernel\appearance.o ^
    kernel\fileops.o ^
    kernel\framebuffer.o ^
    kernel\font.o ^
    kernel\gfx.o ^
    kernel\ata.o ^
    kernel\fat32.o ^
    kernel\elf.o ^
    kernel\vmm.o ^
    kernel\pipe.o ^
    kernel\env.o ^
    kernel\pci.o ^
    kernel\driver.o ^
    kernel\blkdev.o ^
    kernel\partition.o ^
    kernel\usb.o ^
    kernel\usb_hid.o ^
    kernel\usb_storage.o ^
    kernel\usb_uhci.o ^
    kernel\usb_ohci.o ^
    kernel\usb_ehci.o ^
    kernel\usb_xhci.o ^
    kernel\usb_hub.o ^
    kernel\net.o ^
    kernel\rtl8139.o ^
    kernel\arp.o ^
    kernel\ip.o ^
    kernel\icmp.o ^
    kernel\udp.o ^
    kernel\tcp.o ^
    kernel\socket.o ^
    kernel\dns.o ^
    kernel\http.o ^
    kernel\netstream.o ^
    kernel\tls.o ^
    kernel\crypto.o ^
    kernel\bignum.o ^
    kernel\x509.o ^
    kernel\netcmd.o ^
    kernel\download.o ^
    kernel\browser.o ^
    kernel\webengine.o ^
    kernel\dhcp.o ^
    kernel\ntp.o ^
    kernel\httpd.o ^
    kernel\rshell.o ^
    kernel\procfs.o ^
    kernel\termios.o ^
    kernel\posix.o ^
    kernel\dynlink.o ^
    kernel\libc.o ^
    kernel\shell.o ^
    kernel\string.o ^
    kernel\ui_widgets.o ^
    kernel\x11.o ^
    kernel\pe.o ^
    kernel\registry.o ^
    kernel\win32.o ^
    kernel\pkg.o ^
    kernel\script.o ^
    kernel\macho.o ^
    kernel\cocoa.o ^
    kernel\audio.o ^
    kernel\ac97.o ^
    kernel\image.o ^
    kernel\png.o ^
    kernel\gif.o ^
    kernel\jpeg.o ^
    kernel\video.o ^
    kernel\virtio.o ^
    kernel\gpu.o ^
    kernel\sprite.o ^
    kernel\gamepad.o ^
    kernel\game.o ^
    kernel\doom.o ^
    kernel\breakout.o ^
    kernel\accessibility.o ^
    kernel\users.o ^
    kernel\firewall.o ^
    kernel\vnc.o ^
    kernel\des.o ^
    kernel\sync.o ^
    kernel\assistant.o ^
    kernel\mobile.o ^
    kernel\perf.o ^
    kernel\appstore.o ^
    kernel\finale.o ^
    kernel\npfs.o ^
    kernel\persist.o ^
    kernel\macui.o ^
    kernel\menubar.o ^
    kernel\spotlight.o ^
    kernel\kguard.o ^
    kernel\kguard_asm.o ^
    kernel\crashtest.o
if errorlevel 1 (echo [FAIL] Linking & exit /b 1)

REM --- Size guard: boot2.asm loads KERNEL_SECTORS (2816) sectors = 1,441,792
REM     bytes (Phase 57; was 1984 = 1,015,808 while the heap sat at 2MB). A
REM     bigger kernel.bin would silently lose its tail at boot. ---
for %%A in (kernel.bin) do set KSIZE=%%~zA
if %KSIZE% GTR 1441792 (echo [FAIL] kernel.bin is %KSIZE% bytes, over the 1441792-byte boot2 load limit & exit /b 1)
echo [OK] kernel.bin %KSIZE% / 1441792 bytes

REM --- Create OS image ---
echo [BUILD] Creating disk image...
copy /b boot\boot.bin + boot\boot2.bin + kernel.bin nexus.img > nul
if errorlevel 1 (echo [FAIL] Image creation & exit /b 1)

REM --- Pad to 1.44MB floppy size ---
powershell -Command "$f = [System.IO.File]::Open('nexus.img', 'Open'); $size = $f.Length; $f.SetLength(1474560); $f.Close(); Write-Host ('Image size: ' + $size + ' bytes -> padded to 1474560 bytes')"

REM --- Phase 50: bootable ISO generation (El Torito floppy emulation) ---
echo [BUILD] Creating bootable ISO image...
where xorriso >nul 2>&1
if not errorlevel 1 (
    xorriso -as mkisofs -o nexus.iso -b nexus.img -no-emul-boot -boot-load-size 4 -V NEXUSOS nexus.img >nul 2>&1
    if not errorlevel 1 (echo [OK] nexus.iso via xorriso & goto :iso_done)
)
where mkisofs >nul 2>&1
if not errorlevel 1 (
    mkisofs -o nexus.iso -b nexus.img -no-emul-boot -V NEXUSOS . >nul 2>&1
    if not errorlevel 1 (echo [OK] nexus.iso via mkisofs & goto :iso_done)
)
cargo run --release --locked --manifest-path userland/native/Cargo.toml --bin mkiso -- nexus.img nexus.iso
if errorlevel 1 (echo [WARN] ISO generation failed ^(check Cargo output^))
:iso_done

echo.
echo ========================================
echo  BUILD SUCCESS: nexus.img
echo ========================================
echo.
if "%1"=="" exit /b 0
goto :eof

REM ============================================================================
REM Phase 57 apps: build.bat apps -- kernel + userland (libc, Lua, kilo, games,
REM coreutils) and inject the binaries into disk.img's FAT32 volume (/disk/bin,
REM /disk/share). fatput preserves the NPFS and persistence window.
REM ============================================================================
:build_x64
python -I arch\x86_64\build.py %2 %3 %4 %5
exit /b %errorlevel%

:run_desktop
python -I arch\x86_64\build.py desktop %2 %3 %4
exit /b %errorlevel%

REM The games disk (room for Windows games): build.bat games-disk create^|info^|check, build.bat games add^|list^|remove^|get
:run_games
python -I arch\x86_64\build.py %*
exit /b %errorlevel%

:run_vmware
python -I arch\x86_64\build.py vmware %2 %3 %4
exit /b %errorlevel%

:build_apps
call :build
if errorlevel 1 exit /b 1
if not exist disk.img (
    cargo run --release --locked --manifest-path userland/native/Cargo.toml --bin mkfat32 --
    if errorlevel 1 exit /b 1
)
cargo run --release --locked --manifest-path userland/native/Cargo.toml --bin fatput -- disk.img grow --ensure
if errorlevel 1 exit /b 1
cargo run --release --locked --manifest-path userland/native/Cargo.toml --bin build-apps --
exit /b %errorlevel%

:grow_storage
if not exist disk.img (
    cargo run --release --locked --manifest-path userland/native/Cargo.toml --bin mkfat32 --
    if errorlevel 1 exit /b 1
)
set "STORAGE_MIB=%~2"
if not defined STORAGE_MIB set "STORAGE_MIB=1024"
cargo run --release --locked --manifest-path userland/native/Cargo.toml --bin fatput -- disk.img grow "%STORAGE_MIB%"
exit /b %errorlevel%

:build_and_run
call :build
if errorlevel 1 exit /b 1
echo [RUN] Starting QEMU...
if "%QEMU%"=="" (
    echo [ERROR] QEMU not found. Install QEMU or set QEMU path in build.bat
    echo         Download from https://qemu.weilnetz.de/w64/
    exit /b 1
)
REM --- Create FAT32 disk image if needed ---
if not exist disk.img (
    echo [BUILD] Creating 16MB FAT32 disk image...
    cargo run --release --locked --manifest-path userland/native/Cargo.toml --bin mkfat32 --
    if errorlevel 1 exit /b 1
)
cargo run --release --locked --manifest-path userland/native/Cargo.toml --bin fatput -- disk.img grow --ensure
if errorlevel 1 exit /b 1
"%QEMU%" -cpu max -m 2048 -drive file=nexus.img,format=raw,if=floppy -drive file=disk.img,format=raw,if=ide -boot a -vga none -device virtio-vga -display sdl -serial file:serial.log -netdev user,id=net0,hostfwd=tcp::8080-:8080,hostfwd=tcp::2323-:2323,hostfwd=tcp::5900-:5900,hostfwd=tcp::7070-:7070 -device rtl8139,netdev=net0 -audiodev dsound,id=snd0 -device AC97,audiodev=snd0
goto :eof

:build_and_debug
call :build
if errorlevel 1 exit /b 1
echo [RUN] Starting QEMU in debug mode...
if "%QEMU%"=="" (
    echo [ERROR] QEMU not found.
    exit /b 1
)
"%QEMU%" -cpu max -m 2048 -drive file=nexus.img,format=raw,if=floppy -drive file=disk.img,format=raw,if=ide -boot a -vga none -device virtio-vga -display sdl -d int -no-reboot -no-shutdown -serial file:serial.log -netdev user,id=net0 -device rtl8139,netdev=net0 -audiodev dsound,id=snd0 -device AC97,audiodev=snd0
goto :eof

:clean
echo [CLEAN] Removing build artifacts...
del /q kernel\*.o 2>nul
del /q boot\*.bin 2>nul
del /q kernel.bin 2>nul
del /q nexus.img 2>nul
echo [CLEAN] Done.
goto :eof
