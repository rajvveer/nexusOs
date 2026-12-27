#ifndef NEXUS_AURORA_NETSTATUS_H
#define NEXUS_AURORA_NETSTATUS_H
#include <stdbool.h>
#define AURORA_ACTION_NETWORK 47                 /* desktop action: open the Network settings (aurora-app network) */
bool aurora_netstatus_poll(void);                /* true when the menu-bar item must be redrawn (samples every 2 s) */
int aurora_netstatus_draw(int right, int cy);    /* draws the item ending at `right`; returns its left edge */
struct wl_event_loop;
void aurora_netstatus_boot(struct wl_event_loop* loop);   /* start the sampler, run `aurora-app network --apply` once */
/* Aurora's root phase, first thing in main(): pid 1 started as root (the kernel does that for this init: the ELF note in
 * aurora_netstatus.c) starts the root services - nexus-netd, and nexus-polkitd on a FAT32 root - then becomes the
 * desktop user (uid/gid 1000, no capabilities) for good. Exits when that drop fails. No-op when not root. */
void aurora_netstatus_privsep(void);
/* Shut Down ending the programs: the root services stop (they cannot be signalled by the desktop user). */
void aurora_netstatus_shutdown(void);
#endif
