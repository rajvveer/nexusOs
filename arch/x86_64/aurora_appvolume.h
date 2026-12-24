/* Per-application volume (aurora_appvolume.c): the kernel mixer gives every playback substream its own volume (sound.c:
 * the element "PCM Playback Volume" index = substream, /proc/asound/cardN/pcm0p/subM/status owner_pid). Aurora lists the
 * applications playing and sets their volume (control socket "app-volumes", "set-app-volume card=N sub=M percent=P";
 * System Settings > Sound shows them with sliders), remembers the choice per application (its program's file name) in
 * ~/AURORA_APP_VOLUMES and applies it whenever that application opens a substream again (ALSA control events: no polling).
 * The same on FAT32 and ext4 roots: every ALSA program (Chrome, Firefox, Wine, aplay, mpv...) goes through the kernel mixer. */
#ifndef AURORA_APPVOLUME_H
#define AURORA_APPVOLUME_H
struct wl_event_loop;
#define AURORA_APP_VOLUMES ".aurora/app-volumes.conf"
void aurora_appvolume_init(struct wl_event_loop* loop);
void aurora_appvolume_session_changed(void);   /* another user's choices from now on (in memory only; the desktop user's are files) */
#endif
