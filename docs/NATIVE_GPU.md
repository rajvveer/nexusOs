# Native GPU work on Nexus x86-64

The RTX 5070 (10de:2f04) and Radeon integrated adapter (1002:13c0) use the boot framebuffer. The kernel conservatively reserves that scanout in the CPU-visible PCI window. A valid BAR alone gives no information about which GPU addresses the operating system owns.

## Firmware checks

The offline installer accepts the two firmware packages pinned in [hardware-packages.json](../arch/x86_64/hardware-packages.json). Put firmware-amd-graphics.deb and firmware-nvidia-graphics.deb in PACKAGES. The last command writes to an existing, offline image with at least 70 MiB available. The tests use a separate disposable volume.

```powershell
python -I tests/test_gpu_memory.py
python -I tests/test_gpu_firmware.py PACKAGES
python -I arch/x86_64/firmware_install.py test.img --gpu-packages PACKAGES --check
python -I arch/x86_64/firmware_install.py test.img --gpu-packages PACKAGES
```

The installer verifies the packages, reads only named regular files, verifies ten individual SHA-256 pins and includes both package notices. The pins point directly to the shared NVIDIA images used by GB205. No host driver or kernel module is installed. Proprietary blobs are external to this repository.

With the explicit `gpu.fw` option and a matching PCI adapter, the kernel reads one file at a time after root mount and verifies its size, digest and layout. The early boot diagnostic runs before this stage. Inspect the later serial messages. The kernel releases the staging buffer after each check.

* For Blackwell, the parser validates bootloader ranges, FMC container sections, GSP RISC-V ELF metadata, version and the GB20x signature section. The SHA-256 digest identifies the pinned file. The GPU has yet to authenticate and execute the image.
* For Radeon, the parser checks the GC 10.3.6 and SDMA 5.2 candidate firmware headers and payload ranges. Choosing a specific SDMA revision requires hardware IP discovery.

## Command construction

`gpu_copy_encode` encodes linear copies for SDMA 5.2 or an already bound Blackwell C9B5 subchannel. Both ranges must be owned by one context in its GPU virtual address map. The encoder rejects overlap, wraparound, cross-owner access and insufficient capacity before writing the first packet. Tests cover crossing 4 GiB, splitting at 4 MiB and malformed input. These tests execute on the CPU.

An actual submission still needs per-device startup, GPU page tables, queue creation and synchronization, fences, fault recovery and readback. Graphics pipelines and shader execution require additional driver work. There is no vendor doorbell write or acceleration claim in this build. The QEMU graphics tests use virtio-gpu, virgl and Venus.

## Protocol references

* [NVIDIA Blackwell copy class](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/main/kernel-open/nvidia-uvm/clc9b5.h) and [copy method fields](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/main/kernel-open/nvidia-uvm/clc6b5.h)
* [AMD firmware headers](https://github.com/torvalds/linux/blob/v6.15/drivers/gpu/drm/amd/amdgpu/amdgpu_ucode.h) and [SDMA 5.2 commands](https://github.com/torvalds/linux/blob/v6.15/drivers/gpu/drm/amd/amdgpu/sdma_v5_2.c)
