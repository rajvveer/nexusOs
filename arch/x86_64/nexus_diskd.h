/* nexus-diskd wire protocol and client (desk3b): the root disk service (nexus_diskd.c) and its clients - Aurora's
 * automounter (aurora_media.c, non-blocking), Files (aurora_places.c), Disk Utility (aurora_diskutil.c) and udisksctl
 * (udisksctl_user.c) - share these definitions; nexus_diskd_client.c is the blocking client with the polkit agent step.
 *
 * SOCK_STREAM Unix socket /run/nexus-diskd.sock (0666), one request per connection: the request lines, then the client
 * shuts down its sending side (or closes); the subject is the peer's SO_PEERCRED uid. Optional lines after the first:
 *   AUTH <password>     the administrator password an authentication agent collected (CHECKed with nexus-polkitd)
 *   KEY <passphrase>    a LUKS passphrase (UNLOCK, LUKSFORMAT); never logged
 * Requests (DEV = /dev/NAME or /dev/mapper/NAME):
 *   PING                              -> OK nexus-diskd 1
 *   LIST                              -> one "name=... node=... key=value ..." line per block device, then END
 *   MOUNT DEV                         -> OK <mount point>          (/media/<user>/<label>, nosuid,nodev, owned by the caller)
 *   UNMOUNT DEV|POINT                 -> OK
 *   DETACH POINT                      -> OK                         (lazy unmount of a mount whose device is gone)
 *   EJECT DEV  /  POWEROFF DEV        -> OK <message>               (every volume of the drive unmounted, LUKS closed, stopped)
 *   FORMAT DEV fat32|exfat|ext4 LABEL -> OK <formatted device>      (a whole disk first gets a GPT with one partition)
 *   PARTITION DEV gpt|dos             -> OK <new partition>         (a new table with one partition over the disk)
 *   CHECK DEV                         -> OK <message>               (fsck.fat / fsck.exfat / e2fsck)
 *   LUKSFORMAT DEV fat32|exfat|ext4 LABEL (+KEY) -> OK /dev/mapper/<name>  (LUKS2, unlocked, file system inside)
 *   UNLOCK DEV (+KEY)                 -> OK /dev/mapper/<name>
 *   LOCK DEV                          -> OK                         (its mounts unmounted, then closed)
 *   HEALTH DEV                        -> OK key=value ... | UNSUPPORTED <why>   (NVMe SMART / Health log)
 * Failures: AUTH-REQUIRED <action> | DENIED <why> | INVALID <why> | ERROR <message> | BUSY <why>.
 * AUTH-REQUIRED: the client runs its polkit agent (Aurora: aurora-app authenticate <action> --passfd) and repeats the
 * request with "AUTH <password>". */
#ifndef NEXUS_DISKD_H
#define NEXUS_DISKD_H
#include <stdbool.h>
#include <stddef.h>

#define DISKD_SOCKET "/run/nexus-diskd.sock"
#define DISKD_REQUEST_MAX 4096
#define DISKD_REPLY_MAX 16384

/* One exchange (no agent step): the reply's text (all lines, trailing newline removed) in reply. false: the service
 * cannot be reached (reply says why). */
bool diskd_exchange(const char* request, char* reply, size_t size);
/* request (one line, no newline) + optional LUKS passphrase; on AUTH-REQUIRED and interactive the Aurora
 * authentication dialog asks for an administrator's password (app = the requesting program's name) and the request is
 * repeated with it. Returns the final reply as diskd_exchange. */
bool diskd_request(const char* request, const char* key, char* reply, size_t size, bool interactive, const char* app);
bool diskd_available(void);
#endif
