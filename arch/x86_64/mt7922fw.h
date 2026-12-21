/* MT7922 firmware parsing and transfer. No device access or firmware is provided here. */
#ifndef NEXUS_MT7922FW_H
#define NEXUS_MT7922FW_H
#include "../../kernel/types.h"

#define MT7922_PATCH_REGIONS 8
#define MT7922_RAM_REGIONS 16
enum { MT7922_FW_TRUNCATED = -1, MT7922_FW_REGIONS = -2, MT7922_FW_SECTION_TYPE = -3, MT7922_FW_BOUNDS = -4, MT7922_FW_CHIP = -5,
       MT7922_FW_ARGUMENT = -6, MT7922_FW_MODE = -7, MT7922_FW_RESPONSE = -8, MT7922_FW_BUSY = -9 };
struct mt7922_patch_info {
    char build[17], platform[5]; uint32_t hw_sw_ver, patch_ver, regions;
    struct { uint32_t addr, len, offset, sec_info; } region[MT7922_PATCH_REGIONS];
};
struct mt7922_ram_info {
    uint8_t chip, eco, regions, format; char version[11], build[16]; uint64_t payload;
    struct { uint32_t addr, len, offset; uint8_t feature, type; } region[MT7922_RAM_REGIONS];   /* feature bit 6: not downloaded */
};
int mt7922_patch_parse(const uint8_t* data, uint64_t size, struct mt7922_patch_info* out);   /* 0 or MT7922_FW_* */
int mt7922_ram_parse(const uint8_t* data, uint64_t size, struct mt7922_ram_info* out);
#define MT7922_BT_REGIONS 16
struct mt7922_bt_info {
    char build[17], platform[5]; uint32_t regions;
    struct { uint32_t addr, len, offset; } region[MT7922_BT_REGIONS];
};
int mt7922_bt_parse(const uint8_t* data, uint64_t size, struct mt7922_bt_info* out);

/* Callbacks consume borrowed buffers synchronously. The caller supplies immutable,
 * authenticated images and a transport with bounded waits. Negative errors propagate.
 * MCU command includes no TX descriptor. Power and scatter are posted, all others
 * expect a matching response. Return semaphore status for 0x10 and zero otherwise. */
enum mt7922_wifi_state { MT7922_POWER_ON, MT7922_N9_READY };
struct mt7922_wifi_bus {
    void* context;
    int (*mcu)(void*, uint8_t command, const uint8_t* payload, unsigned length);
    int (*wait)(void*, enum mt7922_wifi_state state, unsigned timeout_ms);
};
int mt7922_wifi_load(const struct mt7922_wifi_bus* bus, const uint8_t* patch, uint64_t patch_size,
                     const uint8_t* ram, uint64_t ram_size);

/* PCIe queue interface. submit consumes or copies the packet before returning.
 * receive returns the full packet length and copies its first 36 bytes (RXD + MCU
 * header). Both callbacks must respect the timeout in ms. One transfer at a time. */
struct mt7922_pcie_bus {
    void* context;
    int (*submit)(void*, unsigned tx_ring, const uint8_t* packet, unsigned size, unsigned timeout_ms);
    int (*receive)(void*, uint8_t header[36], unsigned timeout_ms);
    int (*wait)(void*, enum mt7922_wifi_state state, unsigned timeout_ms);
    uint64_t (*clock_ms)(void*);
};
int mt7922_wifi_pcie_load(const struct mt7922_pcie_bus* bus, const uint8_t* patch, uint64_t patch_size,
                          const uint8_t* ram, uint64_t ram_size);

/* HCI commands include opcode and parameter length, no H4 byte. The transport
 * matches the vendor response to the operation and returns the WMT flag for
 * patch requests or zero after successful function enable. */
struct mt7922_bt_bus {
    void* context;
    int (*wmt)(void*, const uint8_t* command, unsigned length);
    int (*delay_ms)(void*, unsigned milliseconds);
    int (*write_uhw)(void*, uint32_t reg, uint32_t value);
};
/* chip_id and fw_version are the probe results from 0x70010200 and 0x80021004. */
int mt7922_bt_load(const struct mt7922_bt_bus* bus, uint32_t chip_id, uint32_t fw_version,
                   const uint8_t* image, uint64_t size);
#endif
