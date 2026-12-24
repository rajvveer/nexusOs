/* Date & Time on desktops without a root service (FAT32 roots; aurora_datetime.c, in the desktop process):
 *   time zone   the desktop user's ~/.aurora/timezone (a tzdata name): Aurora sets TZ=":<zone>" for itself and every
 *               program it starts (FAT32 /etc is not the user's), so the menu-bar clock follows at once and programs
 *               from their next start;
 *   clock       clock_settime(), which the kernel allows the desktop owner on FAT32 roots (timekeeping.c) and which
 *               also sets the CMOS RTC;
 *   NTP         ~/.aurora/datetime.conf "ntp=1" + "server=HOST[:PORT]": an SNTP query (RFC 4330) in a child process at
 *               start, every hour and on request; the clock is stepped when it is off by more than 50 ms.
 * Control commands (aurora_control.h): "datetime" -> "time=.. zone=.. ntp=0|1 server=.. last=..", "set-datetime
 * zone=Z | time=EPOCH | ntp=0|1 [server=S] | sync". ext4 installs use timedatectl + chrony through nexus-polkitd
 * instead (System Settings, aurora_settings_datetime.c). Lines "[64] AURORA DATETIME ..." for tests. */
#ifndef AURORA_DATETIME_H
#define AURORA_DATETIME_H
#include <stdbool.h>
#include <sys/types.h>
struct wl_event_loop;
void aurora_datetime_init(struct wl_event_loop* loop);
bool aurora_datetime_reaped(pid_t pid, int status);   /* an SNTP child */
#endif
