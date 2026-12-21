# Aurora on Linux with GPU and Wi-Fi drivers

This diskless development image runs the NexusOS Aurora compositor and Home app on Debian Linux. The native Nexus kernel has a separate [RZ616 firmware transport](RZ616_PCIE.md). Its existing graphics drivers are unchanged. This image contains a small application set, no persistent storage, no Xwayland or browser, and a privileged diagnostic console in its normal development mode. Keep it isolated.

## Build and test

On Windows with the project's prepared Aurora SDK, Zig, Python and QEMU, run the following from the repository root.

```powershell
.\build.bat hardware --test
```

The builder downloads about 356 MB of packages to `arch/x86_64/out/hardware-deb`. Pass `--cache DIR` to supply a populated cache. The [lock file](../arch/x86_64/hardware-packages.json) pins each Debian trixie or trixie-backports .deb by path, size and SHA-256. The lock was prepared from Debian package indexes authenticated with the [Debian archive key](https://ftp-master.debian.org/keys.html). If a package expires from the mirror, use a verified cached copy. Package copyright files are included in the image under /usr/share/doc. Review source and redistribution requirements before sharing a built image.

The builder resolves kernel module dependencies and verifies the vendor and class aliases for the GPU drivers, the exact MediaTek PCI ID and selected firmware files. A matching alias only indicates a driver candidate. The kernel and compressed initial filesystem land in `arch/x86_64/out/hardware/vmlinuz` and `initrd.gz`. The test uses a fresh VM with two vCPUs, 3 GiB of RAM, virtio VGA, no disks, no external network adapter and no device passthrough. It powers off after opening Home and saves `test.log`. Adding `nexus.demo` alongside `nexus.test` on the guest command line keeps the desktop open. Close QEMU to discard the session.

## GPU path

* NVIDIA 10de:2f04 uses the nouveau module, GB205 firmware and [Mesa NVK](https://docs.mesa3d.org/drivers/nvk.html).
* AMD 1002:13c0 uses amdgpu, AMD firmware and [Mesa RADV](https://docs.mesa3d.org/drivers/radv.html).
* In development mode `nexus-gpu` enumerates adapters, filters PCI IDs and device types, and runs two Vulkan 1.3 workloads on every matching adapter. Only a matching adapter with a successful readback receives its own PASS line. Missing devices have no result. If multiple GPUs succeed, the final successful render supplies the desktop background.
* The renderer allocates and releases device-local image memory, uses a host-visible staging buffer, waits for a fence, checks foreground and background pixels and renders a 1920×1080 sky. When available, VK_EXT_memory_budget provides additional heap budget and usage figures. Integrated and software GPUs may use system memory. The OS driver manages placement and eviction. Aurora still composites windows on the CPU.
* The offline test forces lavapipe, verifies that the normal probe rejects the CPU device and repeats with explicit software selection. The desktop falls back to its standard wallpaper if the sky file is absent.

## Wi-Fi path

The Linux branch uses [mt7921e](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt7921/pci.c), mt76, cfg80211, mac80211 and MT7922 firmware. It never imports network credentials from the host. A development console can use the commands below. A profile must be an existing root-owned mode 0600 wpa_supplicant configuration on the guest. The default control socket directory is /run/wpa_supplicant. The CLI targets one station and prefers DHCPv4. No profile or password is embedded for a real network.

```sh
nexus-wifi status
nexus-wifi on wlan0
nexus-wifi scan wlan0
nexus-wifi connect wlan0 /run/private.conf
nexus-wifi disconnect wlan0
nexus-wifi off wlan0
```

The simulation uses two mac80211_hwsim radios. The access point has its own network namespace so ICMP must cross the virtual wireless link. It verifies the adapter guard and profile permissions, soft block and unblock, WPA2 association, DHCP, two ping replies and disconnect. The simulated radios may log `rfkill: Cannot get wiphy information` in hostapd and wpa_supplicant. The independent sysfs test reads back each soft-block state. There is no internet uplink. A successful test establishes neither a physical radio link nor hardware GPU performance.
