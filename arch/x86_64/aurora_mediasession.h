/* Session media services (aurora_mediasession.c): PipeWire and WirePlumber for the desktop user's session (the video
 * bus of screen sharing: the portal backend publishes captured frames as PipeWire streams), and the D-Bus session bus
 * when no service manager provides one (FAT32 desktop disks have no nexusd). Started by Aurora as its own children when
 * installed (arch/x86_64/media_install.py --groups screencast), each restarted at most 3 times, ended at shutdown.
 * WirePlumber runs video only (media_install.py's 90-nexus-video-only.conf): sound stays with the kernel mixer. */
#ifndef AURORA_MEDIASESSION_H
#define AURORA_MEDIASESSION_H
#include <stdbool.h>
#include <sys/types.h>
struct wl_event_loop;
void aurora_mediasession_start(struct wl_event_loop* loop);
bool aurora_mediasession_reaped(pid_t pid, int status);   /* true: one of ours */
void aurora_mediasession_stop(void);                       /* shutdown: SIGTERM, no restarts */
#endif
