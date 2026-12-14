# RZ616 firmware transfer

The MT7922 code in [mt7922fw.c](../arch/x86_64/mt7922fw.c) prepares Wi-Fi and Bluetooth firmware for PCI 14c3:0616 and USB 0e8d:0616. The USB Bluetooth driver can load a verified patch before registering the HCI controller. The [PCIe firmware transport](RZ616_PCIE.md) manages ownership, DMA rings and MCU command completion for a cold adapter. The optional station mode connects firmware commands and packet queues to the native Wi-Fi stack. All validation to date uses simulated devices.

## Prepare an offline test image

The project does not bundle MediaTek firmware. Obtain the three files under `mediatek/` from the [pinned linux-firmware release](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/20260916/mediatek) and [LICENCE.mediatek](https://gitlab.com/kernel-firmware/linux-firmware/-/raw/20260916/LICENSES/LICENCE.mediatek). Place them together in `DIR` or preserve the `mediatek/` and `LICENSES/` subdirectories. These commands target a disposable, stopped image.

```powershell
python -I arch/x86_64/firmware_install.py test.img --mt7922 DIR --check
python -I arch/x86_64/firmware_install.py test.img --mt7922 DIR
```

Only the second command writes the image. The installer verifies all files, including the licence, and places the images under `/usr/lib/firmware/mediatek/` alongside the existing NIC installation. Wi-Fi firmware transfer is disabled unless the kernel command line includes `rz616.fw` or `rz616.sta`. Bluetooth reads the pinned file from `/lib/firmware/mediatek/` or `/usr/lib/firmware/mediatek/` at boot and retains it for hotplug. The kernel repeats the size and SHA-256 checks. A missing file or absent root permits a warm controller to attempt standard HCI. An invalid file or failed WMT transaction blocks registration for that device.

## Run the tests

From the repository root on Windows, run `python -I tests/test_mt7922fw.py`. To exercise the real images, put the three files named in the `inventory` section of [firmware-lock.json](../arch/x86_64/firmware-lock.json) together in one directory. Run `python -I tests/test_mt7922fw.py --firmware DIR`. The runner checks sizes and SHA-256 digests before the simulator receives the files. With all three images present it also exercises kernel verification, boot, unplug and reattachment using a simulated USB control endpoint.

The pinned 20260916 images produce 220 Wi-Fi scatter packets with entry address 0x0091b000 and 2,069 Bluetooth data packets from two sections. The third Bluetooth section contains metadata. The synthetic tests inject transport failures, malformed offsets, skipped regions, and semaphore and section ownership responses.

## Transport boundary

Both loaders preflight complete images before the first callback. The PCIe and USB drivers authenticate the images and retain them through completion. Parsing checks structure and bounds only. Callbacks consume borrowed buffers synchronously, enforce timeouts and report negative errors. Asynchronous transports must copy or finish using those buffers before returning.

* **Wi-Fi** - After the PCIe driver establishes ownership and prepares WFDMA rings, pass the patch and RAM images to `mt7922_wifi_load`. The PCIe adapter in `mt7922_wifi_pcie_load` supplies MCU descriptors and response matching on command ring 17, and raw scatter on firmware ring 16. See the [MT7921 family queue layout](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt7921/mt7921.h) and [PCIe send path](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt7921/pci_mcu.c). The loader requests power, handles patch ownership and release, encodes download modes and offsets, starts WM, and waits for N9 readiness. The protocol follows the [mt792x startup sequence](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt792x_core.c), [Connac transfer operations](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt76_connac_mcu.c) and [command and mode definitions](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt76_connac_mcu.h).
* **Bluetooth** - Pass the probed chip ID and firmware version to `mt7922_bt_load`. Only MT7922 variant 1 is accepted. The loader sends complete HCI command packets for WMT section queries and data, waits for activation, requests the endpoint reset option through the transport and sends function enable. The [USB driver](../arch/x86_64/btusb.c) probes the chip, validates EP0 events, correlates operations, bounds polling and hands the patched controller to standard HCI. It defers setup until after the root mount so USB storage remains available for the firmware read. See [btmtk firmware and USB sequencing](https://github.com/torvalds/linux/blob/master/drivers/bluetooth/btmtk.c) and [WMT definitions](https://github.com/torvalds/linux/blob/master/drivers/bluetooth/btmtk.h).

The simulation validates command construction and flow. Real Bluetooth chip responses, pairing and connectivity remain unverified. Physical Wi-Fi transfer and MAC integration remain unverified.

## Aurora Bluetooth controls

Open **Network → Bluetooth**. The page reads the first available controller over the [BlueZ management interface](https://bluez.readthedocs.io/en/latest/mgmt-api/). Choose **Turn on**, then **Scan**. The app enables supported SSP, LE and Secure Connections features when powering on. Select a device by name, address and transport. Wait for discovery to finish or choose **Stop** before **Pair & link**. Verify any displayed number on the peer, or enter its requested numeric passkey or PIN. Cancel if the numbers differ.

**Connected** means the kernel reported an active link. **Paired** records a successful pair response during this page session. **Disconnect** releases a link and **Forget** asks the kernel to delete matching keys and disconnect. The page does not persist keys across reboots or provide audio, HID or other application profiles. A pairing attempt may take up to a minute. A controller that is already on may need a power cycle through the page to enable LE.

The kernel applies Aurora's existing network-owner check at each management write. For the local desktop owner it allows only power, discovery, enabling supported host features, explicit pairing with keyboard and display, prompt replies, cancellation, unpairing and disconnection. Raw HCI, monitor access, key loading and debug settings keep their separate capability checks. The management socket withholds key events from clients without CAP_NET_ADMIN. These controls do not turn on global discoverability or advertising.

Run `python -I tests/test_aurora_bluetooth.py` from the repository root for the simulated page. It checks management packets, permission errors, duplicate and truncated reports, transport-specific addresses, pairing prompts, link status, removal and timeout. The separate `tests/test_x64_bluetooth.py` virtual HCI campaign checks the kernel and management permissions in QEMU. Neither simulation establishes physical connectivity.

Aurora's Wi-Fi page also keeps the selected SSID and security mode across refreshes and clears password input if the entry disappears. The command line reports connection success only when the supplicant completes association with the requested SSID. This requires an operational wireless interface. Staging firmware alone does not provide an MT7922 PCIe interface.

## Send a file over Bluetooth Classic

1. In **Network → Bluetooth**, pair with a Classic device that accepts Bluetooth Object Push. Verify the code on both devices. Choose the Classic row if the same device advertises both Classic and LE.
2. Finish or stop scanning. Select the paired or connected device and choose **Send file**. If the receiver requires a file reception mode, enable it there.
3. Pick one file from **Downloads**. Check the full filename below the list and the destination address at the top, then choose **Send file** again. The app reports success only after the receiver acknowledges the final PUT. This confirms protocol acceptance. The receiver controls storage.
4. **Cancel** or leave the Bluetooth page to stop a transfer. The receiver may already have received part of the file.

The sender handles the first 128 eligible regular files directly in Downloads, with printable ASCII basenames up to 95 bytes, excluding hidden files, path separators and colons. The OBEX length field limits each file to 4,294,967,295 bytes. The picker skips symlinks. Before connecting, it opens the selected entry relative to the original directory and checks its device, inode, type and size. Avoid editing a file during transmission. The sender reads from the open descriptor and does not take a snapshot.

This is an outbound client for [Bluetooth Object Push](https://www.bluetooth.com/specifications/specs/object-push-profile-1-2-1/). It queries [SDP](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host/service-discovery-protocol--sdp--specification.html) for service 0x1105, using the standard L2CAP, RFCOMM and OBEX sequence with 16-bit UUIDs in ProtocolDescriptorList. It requests BT_SECURITY_HIGH on RFCOMM before connecting, so an unauthenticated pairing can fail. A failed security request stops the transfer. The kernel checks link authentication, encryption and requested security before each secured RFCOMM data frame. OBEX framing follows the [packet](https://github.com/bluez/bluez/blob/master/gobex/gobex-packet.h) and [header](https://github.com/bluez/bluez/blob/master/gobex/gobex-header.h) definitions. The sender supports continuation, a negotiated packet size, a server connection ID and fragmented stream reads and writes. It does not provide an inbound service, LE file transfer, OBEX password authentication or transfer resumption.

Run `python -I tests/test_aurora_bluetooth.py` to exercise the production sender with a virtual Downloads folder, SDP peer and RFCOMM stream. The test reconstructs the payload, splits OBEX responses into individual bytes and checks rejection, file replacement, cancellation, timeout and cleanup. The test verifies security option requests at the socket boundary. It does not exercise a physical radio or validate interoperability with a specific receiver.
