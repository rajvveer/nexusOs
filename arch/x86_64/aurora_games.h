/* Windows games on the Aurora desktop (aurora_games.c): the games disk as the home of Windows programs, and the
 * frames each client presents (for the frame-rate numbers of tests/test_wine_games.py). */
#ifndef AURORA_GAMES_H
#define AURORA_GAMES_H
#include <stdbool.h>
#include <wayland-server.h>

#define AURORA_GAMES_ROOT "/games"            /* the games disk's mount point (gameplay_install.py, /etc/fstab) */
#define AURORA_GAMES_PREFIX "/games/wine"     /* the Wine prefix on it */
/* After the control socket exists and before any program is started: chooses the Wine prefix of the session
 * (WINEPREFIX for every child unless the environment already names one) and registers the control command "frames". */
void aurora_games_init(void);
bool aurora_games_disk(void);                 /* a writable games disk is mounted (the session's prefix is on it) */
/* A client committed a buffer with new content to one of its surfaces: one presented frame of that client. */
void aurora_games_frame(struct wl_client* client, int width, int height);
#endif
