#ifndef NEXUS_GPU_GSP_H
#define NEXUS_GPU_GSP_H
#include "../../kernel/types.h"

/* Blackwell 570.144 cold-boot resources. The caller owns every DMA page
 * until the device has stopped, including on a timeout after publication. */
#define GSP_WORK_BYTES (181U*4096)
struct gsp_images {
    uint64_t fmc, boot, radix, signature;
    uint32_t boot_size, fw_size, code, data, manifest;
    uint8_t hash[48], key[97], sig[96];
};
struct gsp_io {
    void* context;
    uint32_t (*read)(void*,unsigned);
    void (*write)(void*,unsigned,uint32_t);
    uint64_t (*ms)(void*);
};
enum gsp_phase { GSP_EMPTY, GSP_PREPARED, GSP_POSTED, GSP_ACCEPTED, GSP_FMC_READY };
struct gsp_launch {
    uint32_t packet[217];
    uint64_t args;
    enum gsp_phase phase;
    uint32_t error;
};
int gsp_prepare(struct gsp_launch*, const struct gsp_images*, uint32_t memory_mib, uint8_t* work, uint64_t dma, unsigned bytes);
int gsp_ready(const struct gsp_io*);
int gsp_submit(struct gsp_launch*, const struct gsp_io*);
#endif
