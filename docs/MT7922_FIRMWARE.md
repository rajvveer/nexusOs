# RZ616 firmware transfer

The MT7922 code in [mt7922fw.c](../arch/x86_64/mt7922fw.c) prepares Wi-Fi and Bluetooth firmware for PCI 14c3:0616 and USB 0e8d:0616. Only host tests supply transports. This code does not enable either radio, access hardware, or install firmware.

## Run the tests

From the repository root on Windows, run `python -I tests/test_mt7922fw.py`. To exercise the real images, put the three files named in the `inventory` section of [firmware-lock.json](../arch/x86_64/firmware-lock.json) together in one directory. Run `python -I tests/test_mt7922fw.py --firmware DIR`. The runner checks sizes and SHA-256 digests before the simulator receives the files.

The pinned 20260916 images produce 220 Wi-Fi scatter packets with entry address 0x0091b000 and 2,069 Bluetooth data packets from two sections. The third Bluetooth section contains metadata. The synthetic tests inject transport failures, malformed offsets, skipped regions, and semaphore and section ownership responses.

## Transport boundary

Both loaders preflight complete images before the first callback. A future caller must authenticate and retain immutable images through completion. Parsing checks structure and bounds only. Callbacks consume borrowed buffers synchronously, enforce timeouts and report negative errors. Asynchronous transports must copy or finish using those buffers before returning.

* **Wi-Fi** - After the PCIe driver establishes ownership and prepares WFDMA rings, pass the patch and RAM images to `mt7922_wifi_load`. The transport supplies MCU descriptors and response matching on the command ring, raw scatter on the firmware ring, and hardware state polling. The loader requests power, handles patch ownership and release, encodes download modes and offsets, starts WM, and waits for N9 readiness. The protocol follows the [mt792x startup sequence](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt792x_core.c), [Connac transfer operations](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt76_connac_mcu.c) and [command and mode definitions](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt76_connac_mcu.h).
* **Bluetooth** - Pass the probed chip ID and firmware version to `mt7922_bt_load`. Only MT7922 variant 1 is accepted. The loader sends complete HCI command packets for WMT section queries and data, waits for activation, requests the endpoint reset option through the transport and sends function enable. The transport must validate vendor events, correlate operations, cancel on unplug and hand off to standard HCI only after success. See [btmtk firmware and USB sequencing](https://github.com/torvalds/linux/blob/master/drivers/bluetooth/btmtk.c) and [WMT definitions](https://github.com/torvalds/linux/blob/master/drivers/bluetooth/btmtk.h).

The simulation validates command construction and flow. Physical transport, device responses, radio calibration, Wi-Fi MAC integration and real connection tests remain unverified.
