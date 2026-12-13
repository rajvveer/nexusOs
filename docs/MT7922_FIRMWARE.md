# RZ616 firmware transfer

The MT7922 code in [mt7922fw.c](../arch/x86_64/mt7922fw.c) prepares Wi-Fi and Bluetooth firmware for PCI 14c3:0616 and USB 0e8d:0616. The USB Bluetooth driver can load a verified patch before registering the HCI controller. The Wi-Fi code formats PCIe firmware commands for a supplied WFDMA queue implementation. A physical Wi-Fi adapter still needs ring allocation, ownership, interrupt and data-path support. All validation to date uses simulated devices.

## Prepare an offline test image

The project does not bundle MediaTek firmware. Obtain the three files under `mediatek/` from the [pinned linux-firmware release](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/20260916/mediatek) and [LICENCE.mediatek](https://gitlab.com/kernel-firmware/linux-firmware/-/raw/20260916/LICENSES/LICENCE.mediatek). Place them together in `DIR` or preserve the `mediatek/` and `LICENSES/` subdirectories. These commands target a disposable, stopped image.

```powershell
python -I arch/x86_64/firmware_install.py test.img --mt7922 DIR --check
python -I arch/x86_64/firmware_install.py test.img --mt7922 DIR
```

Only the second command writes the image. The installer verifies all files, including the licence, and places the images under `/usr/lib/firmware/mediatek/` alongside the existing NIC installation. Wi-Fi images are staged only. Bluetooth reads the pinned file from `/lib/firmware/mediatek/` or `/usr/lib/firmware/mediatek/` at boot and retains it for hotplug. The kernel repeats the size and SHA-256 checks. A missing file or absent root permits a warm controller to attempt standard HCI. An invalid file or failed WMT transaction blocks registration for that device.

## Run the tests

From the repository root on Windows, run `python -I tests/test_mt7922fw.py`. To exercise the real images, put the three files named in the `inventory` section of [firmware-lock.json](../arch/x86_64/firmware-lock.json) together in one directory. Run `python -I tests/test_mt7922fw.py --firmware DIR`. The runner checks sizes and SHA-256 digests before the simulator receives the files. With all three images present it also exercises kernel verification, boot, unplug and reattachment using a simulated USB control endpoint.

The pinned 20260916 images produce 220 Wi-Fi scatter packets with entry address 0x0091b000 and 2,069 Bluetooth data packets from two sections. The third Bluetooth section contains metadata. The synthetic tests inject transport failures, malformed offsets, skipped regions, and semaphore and section ownership responses.

## Transport boundary

Both loaders preflight complete images before the first callback. A future caller must authenticate and retain immutable images through completion. Parsing checks structure and bounds only. Callbacks consume borrowed buffers synchronously, enforce timeouts and report negative errors. Asynchronous transports must copy or finish using those buffers before returning.

* **Wi-Fi** - After the PCIe driver establishes ownership and prepares WFDMA rings, pass the patch and RAM images to `mt7922_wifi_load`. The PCIe adapter in `mt7922_wifi_pcie_load` supplies MCU descriptors and response matching on command ring 17, and raw scatter on firmware ring 16. See the [MT7921 family queue layout](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt7921/mt7921.h) and [PCIe send path](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt7921/pci_mcu.c). The loader requests power, handles patch ownership and release, encodes download modes and offsets, starts WM, and waits for N9 readiness. The protocol follows the [mt792x startup sequence](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt792x_core.c), [Connac transfer operations](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt76_connac_mcu.c) and [command and mode definitions](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt76_connac_mcu.h).
* **Bluetooth** - Pass the probed chip ID and firmware version to `mt7922_bt_load`. Only MT7922 variant 1 is accepted. The loader sends complete HCI command packets for WMT section queries and data, waits for activation, requests the endpoint reset option through the transport and sends function enable. The [USB driver](../arch/x86_64/btusb.c) probes the chip, validates EP0 events, correlates operations, bounds polling and hands the patched controller to standard HCI. It defers setup until after the root mount so USB storage remains available for the firmware read. See [btmtk firmware and USB sequencing](https://github.com/torvalds/linux/blob/master/drivers/bluetooth/btmtk.c) and [WMT definitions](https://github.com/torvalds/linux/blob/master/drivers/bluetooth/btmtk.h).

The simulation validates command construction and flow. Real Bluetooth chip responses, pairing and connectivity remain unverified. Wi-Fi has no live PCIe transport or MAC integration yet.
