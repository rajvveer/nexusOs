/* nexus-diskd wire protocol and client (desk3b): the root disk service (nexus_diskd.c) and its clients - Aurora's
 * automounter (aurora_media.c, non-blocking), Files (aurora_places.c), Disk Utility (aurora_diskutil.c) and udisksctl
 * (udisksctl_user.c) - share these definitions; nexus_diskd_client.c is the blocking client.
 *
 * SOCK_STREAM Unix socket /run/nexus-diskd.sock (0666), one request per connection: the request lines, then the client
 * shuts down its sending side (or closes); the subject is the peer's SO_PEERCRED uid. Optional lines after the first:
 *   INTERACTIVE <name>  the client (it calls itself <name>) waits while the user is asked: the service shows Aurora's
 *                       password dialog in the caller's session and goes on with the answer
 *   AUTH <password>     an administrator's password that the client has itself (no desktop session: a terminal, a test)
 *   KEY <passphrase>    a LUKS passphrase (UNLOCK, LUKSFORMAT); never logged
 * Requests (DEV = /dev/NAME or /dev/mapper/NAME):
 *   PING                              -> OK nexus-diskd 1
 *   LIST                              -> one "name=... node=... key=value ..." line per block device, then END
 *   MOUNT DEV                         -> OK <mount point>          (/media/<user>/<label>, nosuid,nodev, owned by the caller)
 *   AUTOMOUNT DEV UID                 -> as MOUNT, for user UID  (only from Aurora, pid 1, and only for the user who has the screen)
 *   UNMOUNT DEV|POINT                 -> OK
 *   DETACH POINT                      -> OK detached | OK not mounted   (lazy unmount of a mount whose device is gone; "detached" also
 *                                        when the service did it on its own in the last minute)
 *   EJECT DEV  /  POWEROFF DEV        -> OK <message>               (every volume of the drive unmounted, LUKS closed, stopped)
 *   FORMAT DEV fat32|exfat|ext4 LABEL -> OK <formatted device>      (a whole disk first gets a GPT with one partition)
 *   PARTITION DEV gpt|dos             -> OK <new partition>         (a new table with one partition over the disk)
 *   CHECK DEV                         -> OK <message>               (fsck.fat / fsck.exfat / e2fsck)
 *   LUKSFORMAT DEV fat32|exfat|ext4 LABEL (+KEY) -> OK /dev/mapper/<name>  (LUKS2, unlocked, file system inside)
 *   UNLOCK DEV (+KEY)                 -> OK /dev/mapper/<name>
 *   LOCK DEV                          -> OK                         (its mounts unmounted, then closed)
 *   HEALTH DEV                        -> OK key=value ... | UNSUPPORTED <why>   (NVMe SMART / Health log)
 * Failures: AUTH-REQUIRED <action> | DENIED <why> | INVALID <why> | ERROR <message> | BUSY <why>.
 * AUTH-REQUIRED: not INTERACTIVE, or there is no desktop session to ask in. Programs of the desktop never handle the
 * user's password: it goes from the dialog to the service only (aurora_authdialog.h, --passfd). */
#ifndef NEXUS_DISKD_H
#define NEXUS_DISKD_H
#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define DISKD_SOCKET "/run/nexus-diskd.sock"
#define DISKD_REQUEST_MAX 4096
#define DISKD_REPLY_MAX 16384
#define DISKD_CLIENTS_MAX 16        /* requests served at the same time ... */
#define DISKD_CLIENTS_PER_USER 12   /* ... and those of one user: the next one is answered BUSY */
#define DISKD_LABEL_MAX 48

/* LABEL as TYPE stores it: FAT32 11 ASCII characters in capitals, exFAT 11 UTF-16 units, ext4 16 bytes; no control characters
 * and none that a file name cannot have on other systems */
static inline bool diskd_label(const char* label, const char* type, char* clean, size_t size) {
    bool fat = !strcmp(type, "fat32"), exfat = !strcmp(type, "exfat"); size_t n = 0, units = 0;
    for (const unsigned char* p = (const unsigned char*)label; *p;) {
        unsigned char c = *p; unsigned more = c < 0x80 ? 0 : c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : 9;
        if (c < 32 || c == 127 || more == 9 || (fat && more) || (!more && strchr("\"*/:<>?\\|", c))) return false;
        unsigned code = more == 1 ? c & 31 : more == 2 ? c & 15 : more == 3 ? c & 7 : c;
        for (unsigned i = 1; i <= more; i++) { if ((p[i] & 0xC0) != 0x80) return false; code = code << 6 | (p[i] & 63); }
        if ((more == 1 && code < 0xA0) || (more == 2 && (code < 0x800 || (code >= 0xD800 && code < 0xE000))) || (more == 3 && (code < 0x10000 || code > 0x10FFFF))) return false;
        units += more == 3 ? 2 : 1; if (n + more + 1 >= size) return false;
        for (unsigned i = 0; i <= more; i++) clean[n++] = fat ? (char)toupper(p[i]) : (char)p[i];
        p += more + 1;
    }
    if (fat ? n > 11 : exfat ? units > 11 : n > 16) return false;
    clean[n] = 0; if (!n) snprintf(clean, size, "%s", fat ? "UNTITLED" : "Untitled");
    return true;
}

/* A connection for the next exchange, made before that is in a child process: diskd_open() here, diskd_use() there. The
 * service takes the process that connected for its client, and an administrator's permission holds for that one (5 minutes,
 * nexus_polkitd.c). -1: not running. */
int diskd_open(void);
void diskd_use(int fd);
/* One exchange: the reply's text (all lines, trailing newline removed) in reply. false: the service
 * cannot be reached (reply says why). */
bool diskd_exchange(const char* request, char* reply, size_t size);
/* request (one line, no newline) + optional LUKS passphrase; interactive: the service may ask the user for an
 * administrator's password (app = this program's name, for the dialog). Returns the final reply as diskd_exchange. */
bool diskd_request(const char* request, const char* key, char* reply, size_t size, bool interactive, const char* app);
bool diskd_available(void);
#endif
