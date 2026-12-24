/* /usr/bin/udisksctl (desk3b): the command-line subset scripts and applications call, over the root disk service
 * nexus-diskd (nexus_diskd.h) instead of udisks2's D-Bus API:
 *   udisksctl mount|unmount|power-off|lock -b DEVICE [--no-user-interaction]
 *   udisksctl unlock -b DEVICE [--key-file FILE] [--no-user-interaction]   (else the passphrase from stdin)
 *   udisksctl info -b DEVICE | status | help
 * Output and exit status follow udisksctl's ("Mounted /dev/sdb1 at /media/nexus/STICK", "Error mounting /dev/sdb1: ...",
 * exit 1). Authorization: nexus-polkitd through the service; without --no-user-interaction the Aurora authentication
 * dialog is the agent (when the action needs an administrator). Installed only where Debian's udisks2 is absent. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include "nexus_diskd.h"

static int usage(void) {
    fprintf(stderr, "Usage:\n  udisksctl COMMAND\n\nCommands:\n  help            Shows this information\n  info            Shows information about an object\n"
                    "  status          Shows high-level status\n  mount           Mount a filesystem\n  unmount         Unmount a filesystem\n"
                    "  unlock          Unlock an encrypted device\n  lock            Lock an encrypted device\n  power-off       Safely power off a drive\n\n"
                    "Use \"udisksctl COMMAND --help\" to get help on each command.\n");
    return 1;
}
static const char* field(const char* line, const char* key, char* out, size_t size) {   /* key=value of a LIST line, %XX decoded */
    out[0] = 0; size_t k = strlen(key); const char* p = line;
    while ((p = strstr(p, key))) {
        if ((p == line || p[-1] == ' ') && p[k] == '=') {
            p += k + 1; size_t n = 0;
            while (*p && *p != ' ' && n + 1 < size) {
                if (p[0] == '%' && p[1] && p[2]) { char hex[3] = {p[1], p[2], 0}; out[n++] = (char)strtol(hex, NULL, 16); p += 3; }
                else out[n++] = *p++;
            }
            out[n] = 0; return out;
        }
        p += k;
    }
    return out;
}
static bool read_passphrase(const char* key_file, char* out, size_t size) {
    out[0] = 0;
    if (key_file) {
        int fd = open(key_file, O_RDONLY | O_CLOEXEC); if (fd < 0) { fprintf(stderr, "Error opening %s: %s\n", key_file, strerror(errno)); return false; }
        ssize_t n = read(fd, out, size - 1); close(fd); if (n <= 0) return false; out[n] = 0; out[strcspn(out, "\n")] = 0; return out[0] != 0;
    }
    struct termios old, quiet; bool tty = isatty(0) && !tcgetattr(0, &old);
    if (tty) { fprintf(stderr, "Passphrase: "); quiet = old; quiet.c_lflag &= (tcflag_t)~ECHO; tcsetattr(0, TCSANOW, &quiet); }
    size_t n = 0; char c; while (n + 1 < size && read(0, &c, 1) == 1 && c != '\n') out[n++] = c;
    out[n] = 0;
    if (tty) { tcsetattr(0, TCSANOW, &old); fprintf(stderr, "\n"); }
    return n > 0;
}
int main(int argc, char** argv) {
    if (argc < 2) return usage();
    if (!strcmp(argv[1], "help") || !strcmp(argv[1], "--help")) { usage(); return 0; }
    const char* command = argv[1]; const char* device = NULL; const char* key_file = NULL; bool interactive = true;
    for (int i = 2; i < argc; i++) {
        if ((!strcmp(argv[i], "-b") || !strcmp(argv[i], "--block-device")) && i + 1 < argc) device = argv[++i];
        else if (!strncmp(argv[i], "--block-device=", 15)) device = argv[i] + 15;
        else if (!strcmp(argv[i], "--no-user-interaction")) interactive = false;
        else if (!strcmp(argv[i], "--key-file") && i + 1 < argc) key_file = argv[++i];
        else if (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--force") || !strcmp(argv[i], "--read-only") || !strcmp(argv[i], "-r")) {}   /* accepted */
        else if ((!strcmp(argv[i], "-t") || !strcmp(argv[i], "--filesystem-type") || !strcmp(argv[i], "-o") || !strcmp(argv[i], "--options")) && i + 1 < argc) i++;
        else { fprintf(stderr, "udisksctl: unknown option %s\n", argv[i]); return 1; }
    }
    static char reply[DISKD_REPLY_MAX]; char request[512];
    if (!strcmp(command, "status")) {
        if (!diskd_exchange("LIST\n", reply, sizeof(reply))) { fprintf(stderr, "Error: %s\n", reply + 6); return 1; }
        printf("MODEL                     REVISION  SERIAL               DEVICE\n--------------------------------------------------------------------------\n");
        for (char* save = NULL, *l = strtok_r(reply, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
            char part[4], dm[4], model[96], name[64]; field(l, "part", part, sizeof(part)); field(l, "dm", dm, sizeof(dm));
            if (strcmp(part, "0") || strcmp(dm, "0")) continue;
            field(l, "model", model, sizeof(model)); field(l, "name", name, sizeof(name));
            for (char* p = model; *p; p++) if (*p == '_') *p = ' ';
            printf("%-25.25s %-9s %-20s %s\n", strcmp(model, "-") ? model : "", "", "", name);
        }
        return 0;
    }
    if (!device) { fprintf(stderr, "Error: no block device given (-b)\n"); return 1; }
    if (strncmp(device, "/dev/", 5) || strchr(device, '\n') || strchr(device, ' ') || strlen(device) > 120) { fprintf(stderr, "Error looking up object for device %s\n", device); return 1; }
    if (!strcmp(command, "info")) {
        if (!diskd_exchange("LIST\n", reply, sizeof(reply))) { fprintf(stderr, "Error: %s\n", reply + 6); return 1; }
        for (char* save = NULL, *l = strtok_r(reply, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
            char node[128], v[600]; field(l, "node", node, sizeof(node)); if (strcmp(node, device)) continue;
            printf("/org/freedesktop/UDisks2/block_devices/%s:\n  org.freedesktop.UDisks2.Block:\n", field(l, "name", v, sizeof(v)));
            printf("    Device:                     %s\n", node);
            printf("    Size:                       %s\n", field(l, "size", v, sizeof(v)));
            printf("    IdType:                     %s\n", strcmp(field(l, "fstype", v, sizeof(v)), "-") ? v : "");
            printf("    IdLabel:                    %s\n", strcmp(field(l, "label", v, sizeof(v)), "-") ? v : "");
            printf("    IdUUID:                     %s\n", strcmp(field(l, "uuid", v, sizeof(v)), "-") ? v : "");
            printf("    HintSystem:                 %s\n", !strcmp(field(l, "system", v, sizeof(v)), "1") ? "true" : "false");
            printf("    HintRemovable:              %s\n", !strcmp(field(l, "removable", v, sizeof(v)), "1") ? "true" : "false");
            printf("  org.freedesktop.UDisks2.Filesystem:\n    MountPoints:                %s\n", strcmp(field(l, "mount", v, sizeof(v)), "-") ? v : "");
            return 0;
        }
        fprintf(stderr, "Error looking up object for device %s\n", device); return 1;
    }
    const char* verb = !strcmp(command, "mount") ? "MOUNT" : !strcmp(command, "unmount") ? "UNMOUNT" : !strcmp(command, "power-off") ? "POWEROFF"
                     : !strcmp(command, "unlock") ? "UNLOCK" : !strcmp(command, "lock") ? "LOCK" : NULL;
    if (!verb) return usage();
    const char* what = !strcmp(command, "mount") ? "mounting" : !strcmp(command, "unmount") ? "unmounting" : !strcmp(command, "power-off") ? "powering off drive"
                     : !strcmp(command, "unlock") ? "unlocking" : "locking";
    char passphrase[256] = "";
    if (!strcmp(command, "unlock") && !read_passphrase(key_file, passphrase, sizeof(passphrase))) { fprintf(stderr, "Error %s %s: no passphrase\n", what, device); return 1; }
    snprintf(request, sizeof(request), "%s %s", verb, device);
    bool ok = diskd_request(request, passphrase[0] ? passphrase : NULL, reply, sizeof(reply), interactive, "udisksctl");
    memset(passphrase, 0, sizeof(passphrase));
    if (!ok || strncmp(reply, "OK", 2)) {
        const char* why = reply; if (!strncmp(why, "ERROR ", 6)) why += 6;
        fprintf(stderr, "Error %s %s: %s\n", what, device, !strncmp(reply, "AUTH-REQUIRED", 13) ? "Not authorized to perform operation" : why);
        return 1;
    }
    const char* detail = reply[2] == ' ' ? reply + 3 : "";
    if (!strcmp(command, "mount")) printf("Mounted %s at %s\n", device, detail);
    else if (!strcmp(command, "unmount")) printf("Unmounted %s.\n", device);
    else if (!strcmp(command, "unlock")) printf("Unlocked %s as %s.\n", device, detail);
    else if (!strcmp(command, "lock")) printf("Locked %s.\n", device);
    return 0;
}
