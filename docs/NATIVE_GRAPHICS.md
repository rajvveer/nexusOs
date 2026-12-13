# Graphics on the Nexus x86-64 kernel

The native graphics stack has two distinct paths.

* On PCI 10de:2f04 and 1002:13c0 the kernel reads the active PCIe Resizable BAR configuration. NVIDIA uses BAR1 and AMD uses BAR0. If the complete boot framebuffer lies inside the verified window, the kernel reserves the display range, protects all other firmware pages and identifies the display in FBIOGET_FSCREENINFO. Missing or malformed configuration preserves the generic boot framebuffer. No BAR is resized. The visible window size cannot establish total or available VRAM.
* With a virtual GPU the Nexus DRM driver uses the same allocator to manage host-visible resources. It checks ownership on mapping, rollback and destruction. A large allocation prefers 2 MiB alignment and falls back to page alignment if a fragmented heap has a smaller gap. The driver retains the existing asynchronous fence and object lifetime rules.

The physical GPU paths still require vendor firmware initialization, GPU virtual memory and engine setup, command submission, interrupts, synchronization, reset and userspace drivers. The firmware framebuffer provides fixed scanout. Rendering through QEMU exercises the virtual GPU.

## Reproduce

From the project root on Windows run the following with the normal x86-64 build dependencies installed.

```powershell
python -I tests/test_gpu_memory.py
python -I arch/x86_64/build.py build
python -I tests/test_x64_gpu.py WORK --whpx
```

The host test uses synthetic PCI config pages and exercises ownership, overlap, overflow and allocator fragmentation. The guest test uploads real vertices and sends vertex and fragment shaders through the native render node. It checks the center and corner pixels and counts foreground and background pixels after readback. Run with a Venus-capable QEMU and `--device=virtio-vga-gl,blob=on,hostmem=4G,venus=on --venus --vga` to also test the host-visible memory path. The [virgl command definitions](https://gitlab.freedesktop.org/mesa/mesa/-/blob/main/src/virtio/virtio-gpu/virgl_protocol.h) and [PCIe register definitions](https://github.com/torvalds/linux/blob/v6.15/include/uapi/linux/pci_regs.h) describe the two interfaces.

Use `build.bat preview --runtime DIR --open home` to boot a temporary Aurora session with a prebuilt Nexus kernel. The directory contains nexus64.img, desktop.elf, aurora_app.elf and a sha256.json manifest with their SHA-256 hashes. Use a trusted source for the directory. Preview stages a disposable overlay of the stopped desktop image, with networking disabled by default.
