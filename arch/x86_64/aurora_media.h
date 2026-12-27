/* Aurora removable media (aurora_media.c): automounts USB drives from kernel block uevents. */
#ifndef AURORA_MEDIA_H
#define AURORA_MEDIA_H
#include <stdbool.h>
#include <sys/types.h>
struct wl_event_loop;
/* Listens on NETLINK_KOBJECT_UEVENT, mounts drives already attached, and reports through notify (the desktop's notice). */
bool aurora_media_init(struct wl_event_loop* loop, void (*notify)(const char* text));
void aurora_media_unlocked(void);   /* the screen is unlocked: the drives that came meanwhile are mounted */
bool aurora_media_reaped(pid_t pid);   /* desktop.c's waitpid loop: true if it was the child that mounts */
#endif
