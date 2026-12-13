#ifndef NEXUS_MT7922DMA_H
#define NEXUS_MT7922DMA_H
#include "mt7922fw.h"

/* Single producer, synchronous firmware transport. All DMA memory is coherent,
 * contiguous, 4 KiB aligned and below 4 GiB. Only this driver owns the rings. */
#define RZ_SLOTS 16
#define RZ_PACKET 4096
struct rz_descriptor { uint32_t address, control, second, info; };
struct rz_memory {
    struct rz_descriptor ring[4][RZ_SLOTS];
    uint8_t payload[4][RZ_SLOTS][RZ_PACKET];
};
struct rz_mmio {
    void* opaque;
    uint32_t (*read)(void*, unsigned);
    void (*write)(void*, unsigned, uint32_t);
    uint64_t (*ms)(void*);
};
struct rz_transport {
    struct rz_mmio io;
    struct rz_memory* memory;
    unsigned next[4];
    bool owned, running, failed;
};
int rz_open(struct rz_transport*, const struct rz_mmio*, struct rz_memory*, uint64_t physical);
struct mt7922_pcie_bus rz_bus(struct rz_transport*);
int rz_stop(struct rz_transport*);
void rz_pci_probe(void);
const char* rz_pci_status(void);
#endif
