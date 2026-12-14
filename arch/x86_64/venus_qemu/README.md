# The QEMU for `build.py desktop --vulkan`

QEMU's own Windows builds cannot hand the guest's Vulkan to the host's graphics card: the part of QEMU and
virglrenderer that does it ("Venus") needs Linux facilities. The WINQ-EMU project ported it to Windows hosts with WHPX
(QEMU 11 and virglrenderer 1.3 forks, alpha): host memory of the graphics driver is mapped into the guest with
`WHvMapGpaRange`, and Vulkan memory is shared through Win32 handles instead of dma-bufs.

NexusOS uses that QEMU only when the launcher is started with `--vulkan`; every other mode stays on the stock QEMU.

## Build (once, about 40 minutes, about 3 GB)
1. Install MSYS2 (https://www.msys2.org) and open its **UCRT64** shell.
2. `bash arch/x86_64/venus_qemu/build_venus_qemu.sh /d/venus-work`
   - `deps`: MSYS2 packages (gcc, meson, ninja, glib2, pixman, SDL2, libepoxy, libslirp, zstd, Vulkan headers and loader)
   - `sources`: the two forks at pinned commits
     (`winq-emu-qemu` 596dd7dd79870ff9eedc260cc7c800243da0ee16 = v11.0.0 + 27,
     `winq-emu-virglrenderer` e80354b8f5a0dedc62374b905a181874682659cc = tag alpha10)
   - `virgl`: virglrenderer with Venus, installed into MSYS2's `/ucrt64`
   - `qemu`: QEMU (x86_64 only, WHPX, OpenGL, virglrenderer, slirp) with `qemu_hidden.patch` and
     `qemu_surface_refresh.patch`
   - `package`: `/d/venus-work/qemu` - `qemu-system-x86_64.exe`, its 21 DLLs and `share/` (firmware), about 115 MB;
     it runs without MSYS2
3. Tell NexusOS where it is:
   `python -I arch\x86_64\nexus_paths.py set NEXUS_QEMU_VENUS D:\venus-work\qemu\qemu-system-x86_64.exe`

## `qemu_hidden.patch`
One line in `ui/sdl2.c`: with `QEMU_SDL_HIDDEN` set, the SDL window is created hidden. The launcher starts every QEMU
with a hidden window and shows it when the guest's USB tablet is active (see `hidden_startup()` in `build.py`); the SDL
of this build does not take the hidden state from the process start-up information as the stock QEMU's does. Tests keep
the window hidden for the whole run.

## `qemu_surface_refresh.patch`
The fork refreshes its display every 1 ms (QEMU: every 30 ms). While the guest shows a plain framebuffer - the BIOS,
NexusOS's boot loader and the kernel until its virtio-gpu driver takes over - every refresh draws and uploads the
whole 1920x1080 picture, because WHPX has no dirty log, and the main thread holds QEMU's big lock while it does. The
guest's port I/O then waits for that lock nearly all the time: the BIOS needed 16 to 29 s, and up to 160 s on a
busy host, to read NexusOS's 3 MB boot image (and the kernel's clock calibration read a wrong TSC frequency, see
"TSC frequency" in `docs/DEVELOPMENT_NOTES.md`). With the patch such a picture is updated every 30 ms and the
kernel starts after about 9 s; a guest picture that is a GL scanout (the running system) keeps the fork's interval.

## What the guest needs
- The kernel's virtio-gpu driver with blob resources and the host-visible memory region (`virtio_gpu.c`, `drm.c`).
- Mesa's Venus driver on the disk: `gamegfx_install.py install DISK.img` (component `venus`, pinned in
  `gamegfx-lock.json`: Debian trixie-backports' Mesa 26.1, because DXVK 3 needs `VK_KHR_load_store_op_none`).
- Presentation through `wl_shm`: Aurora composites on the CPU, so the session sets `MESA_VK_WSI_DEBUG=sw` (`desktop.c`).

## Known limits
- Alpha software from a small project; a Windows host with WHPX and a graphics card with a Vulkan driver are required.
- BIOS boot only was tried (`--uefi` not).
- The launcher runs this mode on the hypervisor's interrupt controller (`kernel-irqchip=on`; `NEXUS_WHPX_APIC=0` turns
  that off): with QEMU's own, every wake-up of another virtual CPU is a round trip through QEMU, and a game's frame
  passes several threads (Unigine Heaven, Direct3D 11: 39 frames a second instead of 64).
- Never type `info mtree -f` into this QEMU's monitor while a Vulkan program runs: it keeps references to the memory
  map, the host can then not unmap Vulkan buffers and the guest's driver waits forever.
