/* Boot-only RZ616 firmware handoff. Do not advertise a network interface here. */
#include "mt7922dma.h"
#include "mt7922mac.h"
#include "netdrv.h"
#include "../../kernel/vga.h"

static const char* status = "PCIe firmware probe disabled (rz616.fw), no data interface";
const char* rz_pci_status(void) { return status; }

static uint32_t read_reg(void* base, unsigned off) { return mmio_read32(base, off); }
static void write_reg(void* base, unsigned off, uint32_t value) { mmio_write32(base, off, value); }
static uint64_t time_ms(void* unused) { (void)unused; return native_clock_ns() / 1000000ULL; }

static const char* transfer(const pci_device_t* device, const uint8_t* patch, uint32_t patch_size,
                            const uint8_t* ram, uint32_t ram_size) {
    uint16_t command = pci_read16(device->bus, device->device, device->function, PCI_COMMAND);
    if (command & 4) return "refused active bus master";
    uint64_t length, address = pci_bar_memory(device, 0, &length);
    if (!address || length < 0xe1000) return "invalid PCI BAR0";
    volatile void* base = pci_mmio_map(address, 0xe1000);
    if (!base) return "cannot map PCI BAR0";
    uint64_t allocation = dma32_alloc(sizeof(struct rz_memory));
    if (!allocation) return "DMA32 allocation failed";
    struct rz_memory* memory = (void*)allocation;
    struct rz_data_memory* data = (void*)dma32_alloc(sizeof(*data));
    if (!data) { arena_free(allocation, sizeof(*memory)); return "data queue allocation failed"; }
    struct rz_link link = {0};
    struct rz_mmio io = {(void*)base, read_reg, write_reg, time_ms};
    struct rz_transport q = {0};
    /* Start with MMIO enabled and legacy interrupts masked. Allow bus mastering
     * only after the queues have been programmed and checked. */
    pci_restore_command(device, command | 0x402);
    int result = rz_open_data(&q, &io, memory, virt_to_phys(memory), &link, data, virt_to_phys(data));
    if (!result) {
        pci_restore_command(device, command | 0x406);
        struct mt7922_pcie_bus bus = rz_bus(&q);
        result = mt7922_wifi_pcie_load(&bus, patch, patch_size, ram, ram_size);
    }
    struct rz_caps caps = {0};
    int capability = result ? -1 : rz_query_caps(&q, &caps);
    int stopped = rz_stop(&q);
    pci_restore_command(device, command);
    uint16_t restored = pci_read16(device->bus, device->device, device->function, PCI_COMMAND);
    /* Quarantine memory on an unconfirmed stop. Never return it to the page allocator. */
    if (stopped || (restored & 4)) return "DMA stop unconfirmed, memory reserved";
    arena_free((uint64_t)data, sizeof(*data));
    arena_free(allocation, sizeof(struct rz_memory));
    if (result == -110) return "firmware transfer timed out";
    if (result == MT7922_FW_BUSY) return "firmware or DMA queues busy";
    if (result) return "PCIe firmware transfer failed";
    if (capability) return "N9 ready, adapter capability query failed";
    return caps.six_ghz ? "N9 ready, MAC and 6 GHz capability read, no data interface"
                        : "N9 ready, MAC and PHY capability read, no data interface";
}

void rz_pci_probe(void) {
    pci_device_t* p = pci_find_device(0x14c3, 0x0616);
    if (!p || p->class_code != 2) return;
    uint8_t *patch = NULL, *ram = NULL;
    uint32_t patch_size = 0, ram_size = 0;
    int rc = netdrv_firmware_load("mediatek/WIFI_MT7922_patch_mcu_1_1_hdr.bin", &patch, &patch_size);
    if (!rc) rc = netdrv_firmware_load("mediatek/WIFI_RAM_CODE_MT7922_1.bin", &ram, &ram_size);
    status = rc ? netdrv_error_name(rc) : transfer(p, patch, patch_size, ram, ram_size);
    if (patch) netdrv_firmware_free(patch, patch_size);
    if (ram) netdrv_firmware_free(ram, ram_size);
    vga_print("[64] RZ616 ");
    vga_print(status);
    vga_print("\n");
}
