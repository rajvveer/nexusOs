/* Non-destructive PCI display handoff. Never infer free VRAM from a BAR. */
#include "native.h"
#include "pcidev.h"
#include "../../kernel/vga.h"
#include "gpu_memory.h"
#include "../../kernel/pci.h"

static struct gpu_adapter adapters[] = {
    {.vendor=0x10de, .device=0x2f04, .bar=1},
    {.vendor=0x1002, .device=0x13c0, .bar=0},
};
const struct gpu_adapter* gpu_adapter_find(uint16_t vendor, uint16_t device) {
    for (unsigned i = 0; i < sizeof(adapters)/sizeof(*adapters); i++)
        if (adapters[i].vendor == vendor && adapters[i].device == device) return &adapters[i];
    return NULL;
}
void gpu_pci_init(void) {
    const struct framebuffer_info* fb = framebuffer_get();
    for (unsigned i = 0; i < sizeof(adapters)/sizeof(*adapters); i++) {
        struct gpu_adapter* a = &adapters[i];
        const pci_device_t* p = pci_find_device(a->vendor, a->device);
        if (!p || p->class_code != 3 || !(pci_read16(p->bus, p->device, p->function, PCI_COMMAND) & 2)) continue;
        a->base = pci_bar_address(p, a->bar);
        const volatile uint32_t* config = pci_ecam_address(0, p->bus, p->device, p->function);
        if (!a->base || !config || config[0] != ((uint32_t)a->device << 16 | a->vendor)) continue;
        a->size = gpu_rebar_size(config, a->bar);
        if (fb) gpu_claim_scanout(a, fb->physical, fb->size);
    }
}

/* Only used by the explicit gpu.hw startup path. Never resize an active
 * framebuffer BAR or enable DMA to discover a chip. */
static bool read_device(void* context, unsigned bar, uint64_t offset, void* dest, unsigned bytes) {
    const pci_device_t* p = context;
    uint64_t base = pci_bar_address(p,bar);
    if (!base || (base & 4095) || base > ~0ULL-offset || ((offset | bytes) & 3)) return false;
    volatile void* m = pci_mmio_map(base+offset,bytes);
    if (!m) return false;
    uint8_t* out = dest;
    for (unsigned i = 0; i < bytes; i += 4) {
        uint32_t value = mmio_read32(m,i);
        for (unsigned j = 0; j < 4; j++) out[i+j] = (uint8_t)(value >> (8*j));
    }
    return true;
}
void gpu_hardware_probe(void) {
    static uint8_t scratch[10240];
    for (unsigned i = 0; i < sizeof(adapters)/sizeof(*adapters); i++) {
        struct gpu_adapter* a = &adapters[i];
        pci_device_t* p = pci_find_device(a->vendor,a->device);
        if (!p || p->class_code != 3 || !(pci_read16(p->bus,p->device,p->function,PCI_COMMAND) & 2)) continue;
        struct gpu_reader io = {p,read_device,a->size,scratch,sizeof(scratch)};
        a->probe_error = gpu_chip_probe(a->vendor,a->device,&io,&a->chip);
        vga_print(i ? "[64] Radeon " : "[64] GeForce ");
        if (a->probe_error) {
            vga_print("hardware discovery incomplete, leaving firmware display active\n");
            continue;
        }
        vga_print(!i ? "GB205" : (a->chip.sdma == 0x050206 ? "GC 10.3.6 SDMA 5.2.6" : "GC 10.3.6 SDMA 5.2.7"));
        vga_print(" memory MiB ");
        char buf[12];
        unsigned pos = sizeof(buf)-1, mb = a->chip.memory_mib;
        buf[pos] = 0;
        do { buf[--pos] = '0'+mb%10; mb /= 10; } while (mb);
        vga_print(buf+pos);
        if (i) vga_print(a->chip.psp_ready ? " PSP mailbox ready" : " PSP mailbox unavailable");
        vga_print("\n");
    }
}

const char* gpu_framebuffer_id(void) {
    if (adapters[0].scanout && !adapters[1].scanout) return "Nexus RTX 5070";
    if (adapters[1].scanout && !adapters[0].scanout) return "Nexus Radeon";
    return "Nexus VBE";
}
