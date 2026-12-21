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
* For Radeon, the parser checks the GC 10.3.6 and SDMA 5.2 candidate firmware headers and payload ranges. When discovery succeeds, the kernel selects the firmware matching the reported SDMA revision.

## Optional hardware discovery

`gpu.hw` includes the firmware checks. It reads the GB205 BOOT0 and memory size registers or the Radeon memory size and IP discovery table. On Radeon the PCI aperture must cover the reported memory and the complete discovery region. The decoder checks both checksums, die and IP bounds, and 32-bit or 64-bit address lists. It accepts GC 10.3.6 with SDMA 5.2.6 or 5.2.7. Missing, inconsistent or unknown data stops this path. The default boot path leaves these registers alone.

On a successful probe the kernel stages each verified image in a private contiguous buffer. The GSP layout has three levels of 4 KiB page addresses and a separate GB20x signature. The Radeon layout carries a read-only GART leaf table for the primary microcode payload. These are host-side staging checks under the identity DMA assumption. The probe releases the buffers before returning. It never installs those pages in a live device or authenticates a bootloader.

### Firmware processor handoff

With `gpu.hw` the GB205 probe holds the three pinned images together while building the WPR metadata, LibOS regions, logging pages, shared queues, FMC boot arguments and chain-of-trust message. It checks the FSP secure boot status through BAR0. A ready FSP only confirms that the firmware processor answered. The kernel frees the unpublished buffers on exit.

[GB205 transport](../arch/x86_64/gpu_gsp.c) sends the first-stage request through an injected register interface. The host tests use all three pinned files and simulated registers. They check message content, timeouts, malformed replies, stale queue state, error codes and lockdown. A request that reached the device cannot be resubmitted using the same launch state. Its owner must retain every referenced page until quiescence is confirmed.

The Radeon probe decodes MP0 from the IP table. On recognized v13 variants it reads the secure OS and kernel mailbox state in BAR5. [PSP transport](../arch/x86_64/gpu_psp.c) builds the kernel ring, SDMA0 load command, response buffer and fence. It requires an exclusive ring, GPU-visible memory controller addresses, a trusted memory region and a working cache flush operation. Tests use synthetic addresses with both pinned SDMA payloads and simulated register and fence updates.

Neither write transport is called on physical hardware by the probe. Live NVIDIA startup still needs RM initialization messages and device ownership. Radeon needs trusted memory allocation and a live GPU address mapping. Neither chip has kernel reset and recovery support for failed submissions.

## Command construction

`gpu_copy_encode` encodes linear copies for SDMA 5.2 or an already bound Blackwell C9B5 subchannel. Both ranges must be owned by one context in its GPU virtual address map. The encoder rejects overlap, wraparound, cross-owner access and insufficient capacity before writing the first packet. Tests cover crossing 4 GiB, splitting at 4 MiB and malformed input. These tests execute on the CPU.

[Queue submission](../arch/x86_64/gpu_queue.c) supports one copy up to 4 MiB on a provisioned channel. It checks the consumer and producer pointers, pins both spans, issues a fence with the transfer and updates the doorbell. Only the expected sequence releases the pins. The caller owns all control mappings and must hold them through teardown. The tests supply simulated registers and completion writes. They cover wraparound, full queues, stale fences and two ranges in the same allocation.

The hardware probe does not provision a channel. The missing steps include authenticated firmware startup, binding an address space, acquiring an exclusive device queue and doorbell, recovery and GPU readback. There is no physical vendor 3D implementation yet. The QEMU graphics tests use virtio-gpu, virgl and Venus.

## Protocol references

* [NVIDIA FSP transaction](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/nouveau/nvkm/subdev/fsp/gh100.c) and [FMC arguments and lockdown](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/nouveau/nvkm/subdev/gsp/gh100.c)
* [AMD PSP v13 mailbox protocol](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/amd/amdgpu/psp_v13_0.c) and [PSP ring structures](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/amd/amdgpu/psp_gfx_if.h)

* [NVIDIA GPFIFO](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/main/kernel-open/nvidia-uvm/clc96f.h) and [Blackwell work submission](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/main/kernel-open/nvidia-uvm/uvm_blackwell_host.c)
* [Nouveau GSP layout](https://github.com/torvalds/linux/blob/v6.15/drivers/gpu/drm/nouveau/nvkm/subdev/gsp/r535.c) and [GB205 identification](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/nouveau/nvkm/engine/device/base.c)
* [AMD IP discovery](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/amd/amdgpu/amdgpu_discovery.c) and [GPU page attributes](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/amd/amdgpu/amdgpu_vm.h)

* [NVIDIA Blackwell copy class](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/main/kernel-open/nvidia-uvm/clc9b5.h) and [copy method fields](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/main/kernel-open/nvidia-uvm/clc6b5.h)
* [AMD firmware headers](https://github.com/torvalds/linux/blob/v6.15/drivers/gpu/drm/amd/amdgpu/amdgpu_ucode.h) and [SDMA 5.2 commands](https://github.com/torvalds/linux/blob/v6.15/drivers/gpu/drm/amd/amdgpu/sdma_v5_2.c)
