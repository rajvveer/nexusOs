/* Non-destructive PCI display handoff. Never infer free VRAM from a BAR. */
#include "native.h"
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
const char* gpu_framebuffer_id(void) {
    if (adapters[0].scanout && !adapters[1].scanout) return "Nexus RTX 5070";
    if (adapters[1].scanout && !adapters[0].scanout) return "Nexus Radeon";
    return "Nexus VBE";
}
