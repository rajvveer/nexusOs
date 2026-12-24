/* NexusOS core updates as the desktop shows them. nexus-update (services/nexus-update, root) checks, downloads and
 * installs; everything here only reads what it wrote: /var/lib/nexus/update/state and /usr/lib/nexus/release.
 * aurora_update.c is linked into Aurora and the applications, aurora_update_notice.c into Aurora only. */
#ifndef AURORA_UPDATE_H
#define AURORA_UPDATE_H
#include <stdbool.h>
#include <stddef.h>

enum aurora_update_status {
    UPDATE_NONE,          /* the update server was never asked */
    UPDATE_CURRENT,       /* asked, nothing newer */
    UPDATE_AVAILABLE,     /* a newer version can be downloaded */
    UPDATE_READY,         /* it is downloaded and verified */
    UPDATE_INSTALLED,     /* it starts at the next boot */
    UPDATE_ROLLED_BACK,   /* it was installed but did not start: the previous version runs */
    UPDATE_UNSUPPORTED    /* this installation has no boot slots for updates: reason */
};
enum aurora_update_activity { UPDATE_IDLE, UPDATE_CHECKING, UPDATE_DOWNLOADING, UPDATE_INSTALLING };
struct aurora_update {
    enum aurora_update_status status; enum aurora_update_activity activity;   /* activity: a run that is alive now */
    int percent, error_code;                       /* of the download; exit status of the last failed run, 0 none */
    long long size, checked;                       /* bytes of the update; time of the server's last answer, 0 never */
    char running[72], version[72];                 /* this system's version; the offered or installed one */
    char reason[400], error[400], last[200];       /* last: "updated V ...", "rolled-back V ...", "pending V ..." */
    char notes[4096];                              /* what is new, one line each */
};
bool aurora_update_read(struct aurora_update* update);      /* false: no state yet (running is filled anyway) */
void aurora_release(char* out, size_t size);                /* the running system's version, "" when it has none */

struct wl_event_loop;
void aurora_update_notices(struct wl_event_loop* loop);     /* tell the user: ready, updated, did not start */
#endif
