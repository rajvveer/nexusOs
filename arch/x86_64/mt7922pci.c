/* MT7922 firmware probe or explicit, experimental PCIe station. */
#include "mt7922dma.h"
#include "mt7922mac.h"
#include "netdrv.h"
#include "power.h"
#include "wifi.h"
#include "boot_info.h"
#include "mt7922station.h"
#include "../../kernel/vga.h"

static const char* status = "PCIe firmware probe disabled (rz616.fw), no data interface";
const char* rz_pci_status(void) { return status; }

static uint32_t read_reg(void* base, unsigned off) { return mmio_read32(base, off); }
static void write_reg(void* base, unsigned off, uint32_t value) { mmio_write32(base, off, value); }
static uint64_t time_ms(void* unused) { (void)unused; return native_clock_ns() / 1000000ULL; }

/* Static lifetime while the opt-in station is registered. The probe-only
 * path releases both allocations after the controller has quiesced. */
static struct {
    struct rz_transport transport;
    struct rz_link link;
    struct rz_station station;
    struct wifi_radio* radio;
    const pci_device_t* device;
    uint16_t command;
    uint64_t submitted[RZ_TX_DEPTH];
    bool failed, stopped;
} adapter;

bool rz_pci_active(void) { return adapter.radio && !adapter.failed; }

static void fail_station(void) {
    adapter.failed = true;
    status = "station stopped after controller error";
}
static void completion(void* opaque, const struct rz_result* result) {
    wifi_tx_status(opaque, result->cookie, result->acked);
}
static void inbound(void* opaque, const struct rz_mpdu* mpdu) {
    struct wifi_radio* r = opaque;
    if (!rz_pci_active() || !(r->vif->dev->flags & IFF_UP) || mpdu->freq != r->freq) return;
    struct wifi_rx_status info = {mpdu->freq, mpdu->signal, 0};
    wifi_rx(r, mpdu->frame, mpdu->length, &info);
}
static int send_frame(struct wifi_radio* r, const uint8_t* frame, unsigned n, uint64_t cookie) {
    struct rz_station* s = &adapter.station;
    if (!rz_pci_active() || !s->enabled || !(r->vif->dev->flags & IFF_UP) || r->freq != s->frequency) return -100;
    if (n < 24 || (!s->joined && (frame[0] & 12) == 8)) return -22;
    int id = rz_link_send(&adapter.link, s->joined && !(frame[4] & 1) ? 1 : 0, 0, frame, n, cookie);
    if (id < 0) { if (id == -19) fail_station(); return id; }
    adapter.submitted[id] = native_clock_ns();
    return 0;
}
static int tune(struct wifi_radio* r, unsigned freq) {
    if (!rz_pci_active()) return -19;
    int rc = rz_station_tune(&adapter.station, freq, r->scanning);
    if (rc && rc != -95) fail_station();
    return rc;
}
static int prepare_peer(struct wifi_radio* r, const struct wifi_bss* b) {
    if (!rz_pci_active() || r != adapter.radio || b->freq != adapter.station.frequency) return -19;
    return rz_station_profile(&adapter.station,b->beacon_int,b->capability,b->signal_mbm/100,
                              b->ies,b->ies_len,b->beacon_ies,b->beacon_ies_len);
}
static int set_peer(struct wifi_radio* r, const uint8_t* bssid, uint16_t aid) {
    (void)r;
    if (!rz_pci_active()) return -19;
    int rc = rz_station_join(&adapter.station, bssid, aid);
    if (rc && rc != -22) fail_station();
    return rc;
}
static void mode(struct wifi_radio* r) {
    if (!rz_pci_active()) return;
    struct rz_station* s = &adapter.station;
    if (r->vif->sme == WIFI_IDLE && s->joined && set_peer(r, NULL, 0)) return;
    if (r->scanning != s->scanning && rz_station_filter(s, r->scanning)) fail_station();
}
static int quiesce(void) {
    if (adapter.stopped) return 0;
    const pci_device_t* dev = adapter.device;
    int rc = rz_stop(&adapter.transport);
    pci_restore_command(dev, adapter.command);
    if (pci_read16(dev->bus,dev->device,dev->function,PCI_COMMAND) & 4) return -5;
    adapter.stopped = true;
    return rc;
}
static int suspend_station(void* context, unsigned state) {
    (void)context; (void)state;
    if (!adapter.radio || adapter.stopped) return 0;
    if (!adapter.failed) rz_station_down(&adapter.station);
    adapter.failed = true;
    status = "station stopped for sleep, cold boot required";
    netdev_set_carrier(adapter.radio->vif->dev, false);
    return quiesce();
}
static void resume_station(void* context, unsigned state) {
    (void)context; (void)state;
    if (!adapter.radio) return;
    pci_restore_command(adapter.device,adapter.command);
    vga_print("[64] RZ616 offline after sleep, cold boot required\n");
}
static const struct pm_ops station_pm = {"rz616",suspend_station,resume_station,NULL};
static void pump(struct wifi_radio* r) {
    if (!adapter.failed && rz_station_events(&adapter.station)) fail_station();
    for (unsigned i = 0; i < RZ_TX_DEPTH && !adapter.failed; i++) {
        int rc = rz_link_receive(&adapter.link, r, inbound);
        if (rc == -11) break;
        if (rc == -22 || rc == -74) continue; /* malformed or unsupported MPDU */
        if (rc < 0) fail_station();
    }
    uint64_t time = native_clock_ns();
    for (unsigned i = 0; i < RZ_TX_DEPTH; i++) {
        struct rz_tx_slot* slot = &adapter.link.pool.slots[i];
        if (!slot->active || (!adapter.failed && time - adapter.submitted[i] < 3000000000ULL)) continue;
        /* A late TXS may be lost. Never recycle a payload still owned by DMA. */
        if (!slot->reported && slot->cookie) wifi_tx_status(r, slot->cookie, false);
        slot->reported = true;
        if (slot->released) slot->active = false;
        else if (!adapter.failed) fail_station();
    }
    if (adapter.failed) {
        r->poll = NULL;
        netdev_set_carrier(r->vif->dev, false);
        if (quiesce()) status = "DMA stop unconfirmed, buffers quarantined";
        vga_print("[64] RZ616 "); vga_print(status); vga_print("\n");
    }
}
static void destroy(struct wifi_radio* r) {
    (void)r;
    if (!adapter.failed) rz_station_down(&adapter.station);
    quiesce();
    adapter.radio = NULL;
}
static const struct wifi_driver_ops station_ops = {send_frame, tune, mode, destroy};
static int attach(const struct rz_caps* caps, const uint8_t* ram, unsigned bytes) {
    int rc = rz_station_start(&adapter.station, &adapter.transport, caps, ram, bytes);
    if (rc) return rc;
    rc = pm_register(&station_pm);
    if (rc) { rz_station_down(&adapter.station); return rc; }
    struct wifi_radio* r;
    rc = wifi_radio_register(&station_ops, &adapter, caps->address, &r);
    if (rc) { rz_station_down(&adapter.station); return rc; }
    r->poll = pump;
    r->prepare_peer = prepare_peer;
    r->set_peer = set_peer;
    r->station_max_freq = 2462;
    adapter.link.completion = completion;
    adapter.link.completion_context = r;
    adapter.radio = r;
    return 0;
}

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
    adapter.device = device;
    adapter.command = command;
    struct rz_mmio io = {(void*)base, read_reg, write_reg, time_ms};
    struct rz_transport* q = &adapter.transport;
    /* Start with MMIO enabled and legacy interrupts masked. Allow bus mastering
     * only after the queues have been programmed and checked. */
    pci_restore_command(device, command | 0x402);
    int result = rz_open_data(q, &io, memory, virt_to_phys(memory), &adapter.link, data, virt_to_phys(data));
    if (!result) {
        pci_restore_command(device, command | 0x406);
        struct mt7922_pcie_bus bus = rz_bus(q);
        result = mt7922_wifi_pcie_load(&bus, patch, patch_size, ram, ram_size);
    }
    struct rz_caps caps = {0};
    int capability = result ? -1 : rz_query_caps(q, &caps);
    bool station = boot_option("rz616.sta");
    if (station && !capability && !attach(&caps,ram,ram_size)) return "station registered, polled 2.4 GHz";
    int stopped = rz_stop(q);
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
    if (station) return "station initialization failed, no data interface";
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
