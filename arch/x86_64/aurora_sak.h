/* The secure attention key (aurora_sak.c): Super+Escape, handled by Aurora before anything else sees the keyboard -
 * applications, the input method, the screen reader's keyboard monitor and its grabs. Only physical keyboards reach
 * it: keys an input method injects (zwp_virtual_keyboard_v1) go straight to the focused application.
 *   - the focused window is the genuine authentication dialog (its process runs Aurora's own /bin/aurora-app
 *     authenticate, checked through /proc when its Wayland connection was made - not anything the client says -, with
 *     no LD_PRELOAD / LD_LIBRARY_PATH / LD_AUDIT, no system call filter and in Aurora's own namespaces, and the dialog
 *     makes itself non-dumpable once connected, so another process of the user cannot ptrace it or read its memory; what
 *     a debugger changed in it before that moment is not seen): a banner
 *     confirms it and says, in the dialog's own words (aurora_authtext.h), which application wants to do what: the
 *     account operation or the program that would run as root, not the description its starter gave;
 *   - anything else (another window, a full-screen look-alike, nothing): the real lock screen comes up at once, saying
 *     that the window was not a NexusOS dialog;
 *   - on the lock screen or the greeter: it confirms that this is the NexusOS lock screen.
 * Lines "[64] AURORA SAK ..." for tests. */
#ifndef AURORA_SAK_H
#define AURORA_SAK_H
#include <stdbool.h>
#include <sys/types.h>
#include <wayland-server-core.h>

/* The genuine dialog's connection. While it has the keyboard nothing that another program draws lies above the windows
 * (desktop.c dialog_client()): what the dialog says can be read. */
bool aurora_sak_dialog(struct wl_client* client);
/* A key event (evdev code) with Super held or not: true when it is (part of) the secure attention key. */
bool aurora_sak_key(unsigned key, bool pressed, bool super_held);
void aurora_sak_init(struct wl_display* display);   /* watches new clients for the dialog */
/* Nothing was added to this process (the loader's variables, a debugger) and it is in Aurora's own namespaces: what its
 * program file is counts only then (aurora_screencopy.c asks for the programs that may see the screen). */
bool aurora_sak_untouched(pid_t pid);
/* fd: a Unix connection. The program that connected still runs in the peer process, and no other process had a way into
 * it: only then does /proc/PEER describe who is at the other end (ask this after reading /proc). */
bool aurora_same_program(int fd);

/* ---- services of desktop.c ---- */
pid_t aurora_host_focus_pid(char* app_id, unsigned size, struct wl_client** client);   /* the focused toplevel's client, 0 when none */
/* ---- services of aurora_lock.c ---- */
void aurora_lock_sak(const char* text);                     /* the lock screen's status line */
#endif
