#ifndef NEXUS_GPU_PSP_H
#define NEXUS_GPU_PSP_H
#include "../../kernel/types.h"

/* PSP v13 kernel ring. All addresses are GPU MC addresses in an existing
 * device mapping. No conversion from a CPU pointer or raw DMA address. */
struct psp_io {
    void* context;
    uint32_t (*read)(void*,unsigned mailbox);
    void (*write)(void*,unsigned mailbox,uint32_t);
    uint64_t (*ms)(void*);
    void (*flush)(void*);
};
struct psp_pages {
    uint32_t ring[1024], cmd[1024], fence[1024];
};
enum psp_phase { PSP_IDLE, PSP_BINDING, PSP_BOUND, PSP_PENDING, PSP_LOADED, PSP_ERROR };
struct psp_session {
    struct psp_pages* pages;
    uint64_t mc, loaded;
    uint32_t seq, status;
    enum psp_phase phase;
};
int psp_sdma_frame(struct psp_pages*, uint64_t mc, unsigned wptr, uint32_t seq, uint64_t image, unsigned bytes);
int psp_bind(struct psp_session*, struct psp_pages*, uint64_t mc, const struct psp_io*);
int psp_load_sdma(struct psp_session*, const struct psp_io*, uint64_t image, unsigned bytes);
#endif
