/* nexus-netd: the root network service (/usr/libexec/nexus-netd).
 *
 * The desktop session (uid 1000) holds no network administration rights (netlink.c netlink_admin is CAP_NET_ADMIN
 * only). This service runs as root - started by Aurora's root phase on both root types (aurora_netstatus.c privsep:
 * pid 1 starts as root, starts it, then becomes the desktop user) - and is the one place where network settings change:
 *   - at start: /etc/nexus/network.conf is applied (the settings the session used to keep in
 *     /home/nexus/.aurora/network.conf are imported once, through the same strict validation), then saved Wi-Fi
 *     networks reconnect through the system wpa_supplicant it runs (/run/nexus-wpa, /var/lib/nexus/wpa_supplicant-IFACE.conf:
 *     root-private, also on FAT32 by kernel policy)
 *   - requests on /run/nexus-netd.sock (SOCK_STREAM, mode 0666, one request per connection, the subject is the peer's
 *     SO_PEERCRED uid). Changes are authorized through nexus-polkitd (org.nexus.network.configure, auth_admin_keep):
 *     QUERY on behalf of the peer; CHALLENGE becomes "AUTH-REQUIRED" (the client runs the Aurora authentication dialog,
 *     which CHECKs with the broker, and asks again within the 5-minute keep), or the request carries "AUTH <password>"
 *     and netd CHECKs it on the peer's behalf. Root peers are authorized; without a broker other peers are refused.
 * Requests (first line; replies are one line unless stated):
 *   PING                                  -> OK nexus-netd 1
 *   GET                                   -> the settings file text, then END
 *   APPLY                                 -> OK <message> | ERROR <message>       (re-apply the saved settings)
 *   SET  [AUTH <password>] key=value... END -> OK <message> | AUTH-REQUIRED | DENIED <why> | INVALID <why> | ERROR <message>
 *   WPA IFACE COMMAND                     -> wpa_supplicant's reply; read-only commands and SCAN only
 *   WIFI-START IFACE                      -> OK | ERROR <why>
 *   WIFI-CONNECT IFACE SSIDHEX SECURITY [SECRETHEX] [AUTH <password> on the next line] -> as SET
 *   WIFI-FORGET IFACE SSIDHEX [AUTH ...]  -> as SET
 * Hostile input: a request must arrive within 5 s and fit 8 KiB; every value is validated (netcfg_validate, Wi-Fi names
 * and passphrases without quotes/backslashes/control characters, interface names wl[a-z0-9]); imported legacy Wi-Fi
 * networks keep only whitelisted keys (a user file must never reach wpa_supplicant's engine/module options as root).
 * Log lines "[64] NETD ..." go to the console (never a password or passphrase). */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "netcfg.h"
#include "privileged.h"

#define BROKER "/run/nexus-polkit.sock"
#define WPA_DIR "/run/nexus-wpa"
#define WPA_CONF_FMT "/var/lib/nexus/wpa_supplicant-%s.conf"
#define USER_WPA_FMT "/home/nexus/.aurora/wpa_supplicant-%s.conf"
#define REQUEST_MAX 8192

static struct netcfg current;
static unsigned serial;
static void wipe(void* p, size_t n) { volatile char* c = p; while (n--) *c++ = 0; }
static void say(const char* format, const char* a, const char* b) { printf(format, a ? a : "", b ? b : ""); fflush(stdout); }

/* ---- the broker ---- */
static bool broker(const char* line, char* reply, size_t size) {
    reply[0] = 0;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) return false;
    struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s", BROKER);
    struct timeval tv = {15, 0}; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    size_t used = 0;
    if (!connect(s, (struct sockaddr*)&a, sizeof(a)) && write(s, line, strlen(line)) == (ssize_t)strlen(line))
        while (used + 1 < size) { ssize_t n = read(s, reply + used, size - 1 - used); if (n <= 0) break; used += (size_t)n; if (memchr(reply, '\n', used)) break; }
    close(s); reply[used] = 0; reply[strcspn(reply, "\n")] = 0;
    return used > 0;
}
/* 1 authorized, 0 authentication required, -1 denied (why). c: the client; what the user allowed is remembered for its process */
static int authorize(int c, unsigned uid, const char* password, char* why, size_t size) {
    if (uid == 0) return 1;
    char line[400], reply[128]; struct ucred peer; socklen_t length = sizeof(peer);
    if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &peer, &length)) { snprintf(why, size, "not-authorized"); return -1; }
    if (password) snprintf(line, sizeof(line), "CHECK %u:%d %s %s\n", uid, (int)peer.pid, NETCFG_ACTION, password);
    else snprintf(line, sizeof(line), "QUERY %u:%d %s\n", uid, (int)peer.pid, NETCFG_ACTION);
    bool ok = broker(line, reply, sizeof(reply)); wipe(line, sizeof(line));
    if (!ok) { snprintf(why, size, "no-broker"); return -1; }
    if (!strcmp(reply, "AUTHORIZED")) return 1;
    if (!strcmp(reply, "CHALLENGE")) return 0;
    snprintf(why, size, "%s", !strncmp(reply, "DENIED ", 7) ? reply + 7 : "not-authorized");
    return -1;
}

/* ---- settings ---- */
static void boot_settings(void) {
    netcfg_defaults(&current);
    if (!netcfg_load_file(&current, NETCFG_CONF)) {
        struct netcfg legacy; netcfg_defaults(&legacy); char why[64];
        if (netcfg_load_file(&legacy, NETCFG_USER_CONF) && !netcfg_validate(&legacy, why, sizeof(why))) {   /* once: the session's old copy */
            mkdir("/etc/nexus", 0755);
            if (!netcfg_save(&legacy, NETCFG_CONF)) say("[64] NETD imported %s%s\n", NETCFG_USER_CONF, "");
            current = legacy;
        }
    }
    char why[64]; if (netcfg_validate(&current, why, sizeof(why))) { say("[64] NETD saved settings invalid (%s): defaults used\n", why, NULL); netcfg_defaults(&current); }
    char message[200] = ""; int errors = netcfg_apply(&current, true, NULL, message, sizeof(message));
    printf("[64] NETWORK SETTINGS APPLIED dhcp=%d static4=%s dns=%s firewall=%d allow_tcp=%s slaac=%d static6=%s errors=%d %s (nexus-netd)\n",
           current.dhcp, current.static4[0] ? current.static4 : "-", current.dns[0] ? current.dns : "-", current.firewall, current.allow_tcp,
           current.slaac, current.static6[0] ? current.static6 : "-", errors, errors ? message : "");
    fflush(stdout);
}

/* ---- Wi-Fi: the system wpa_supplicant ---- */
static bool iface_ok(const char* s) {
    size_t n = strlen(s); if (n < 3 || n >= IFNAMSIZ || strncmp(s, "wl", 2)) return false;
    for (const char* p = s; *p; p++) if (!(islower((unsigned char)*p) || isdigit((unsigned char)*p))) return false;
    return if_nametoindex(s) != 0;
}
static bool wpa(const char* iface, const char* command, char* reply, size_t size) {
    reply[0] = 0;
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0); if (fd < 0) return false;
    struct sockaddr_un local = {.sun_family = AF_UNIX}, peer = {.sun_family = AF_UNIX};
    snprintf(local.sun_path, sizeof(local.sun_path), WPA_DIR "/client-%d-%u", (int)getpid(), serial++);
    snprintf(peer.sun_path, sizeof(peer.sun_path), WPA_DIR "/%s", iface);
    unlink(local.sun_path);
    bool ok = !bind(fd, (struct sockaddr*)&local, sizeof(local)) && !connect(fd, (struct sockaddr*)&peer, sizeof(peer)) &&
              send(fd, command, strlen(command), 0) == (ssize_t)strlen(command);
    while (ok) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 4000) <= 0) { ok = false; break; }
        ssize_t n = recv(fd, reply, size - 1, 0); if (n < 0) { ok = false; break; }
        reply[n] = 0; if (reply[0] != '<') break;   /* unsolicited events are skipped */
    }
    close(fd); unlink(local.sun_path);
    return ok;
}
static bool wpa_ok(const char* iface, const char* command) { char r[64]; return wpa(iface, command, r, sizeof(r)) && !strncmp(r, "OK", 2); }
/* A value from a legacy (user-written) configuration: a quoted string without quotes/backslashes, or a plain token. */
static bool safe_value(const char* v) {
    size_t n = strlen(v); if (!n || n > 130) return false;
    if (v[0] == '"') { if (n < 2 || v[n - 1] != '"') return false; for (size_t i = 1; i + 1 < n; i++) if (v[i] == '"' || v[i] == '\\' || (unsigned char)v[i] < 0x20 || (unsigned char)v[i] > 0x7E) return false; return true; }
    for (const char* p = v; *p; p++) if (!(isalnum((unsigned char)*p) || *p == '-' || *p == '_' || *p == ' ')) return false;
    return true;
}
/* Import the session's saved networks once (only network blocks, only whitelisted keys). */
static void import_networks(const char* iface, FILE* out) {
    char path[128]; snprintf(path, sizeof(path), USER_WPA_FMT, iface);
    FILE* in = fopen(path, "re"); if (!in) return;
    static const char* const keys[] = {"ssid", "psk", "key_mgmt", "ieee80211w", "sae_password", "priority", "scan_ssid"};
    char line[256]; bool inside = false; unsigned imported = 0;
    while (fgets(line, sizeof(line), in)) {
        line[strcspn(line, "\r\n")] = 0; char* p = line; while (*p == ' ' || *p == '\t') p++;
        if (!inside) { if (!strcmp(p, "network={")) { inside = true; fputs("network={\n", out); } continue; }
        if (!strcmp(p, "}")) { inside = false; fputs("}\n", out); imported++; continue; }
        char* eq = strchr(p, '='); if (!eq) continue; *eq = 0;
        for (unsigned i = 0; i < sizeof(keys) / sizeof(*keys); i++) if (!strcmp(p, keys[i]) && safe_value(eq + 1)) { fprintf(out, "\t%s=%s\n", p, eq + 1); break; }
    }
    if (inside) fputs("}\n", out);
    fclose(in); wipe(line, sizeof(line));
    printf("[64] NETD imported %u Wi-Fi network(s) of the session\n", imported); fflush(stdout);
}
static bool ensure_supplicant(const char* iface, char* why, size_t size) {
    char r[64]; if (wpa(iface, "PING", r, sizeof(r)) && !strncmp(r, "PONG", 4)) return true;
    if (access("/usr/sbin/wpa_supplicant", X_OK)) { snprintf(why, size, "wpa_supplicant is not installed"); return false; }
    mkdir(WPA_DIR, 0700); chmod(WPA_DIR, 0700);
    char conf[128]; snprintf(conf, sizeof(conf), WPA_CONF_FMT, iface);
    if (access(conf, F_OK)) {
        mkdir("/var/lib/nexus", 0700);
        int fd = open(conf, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) { snprintf(why, size, "cannot create %s: %s", conf, strerror(errno)); return false; }
        FILE* f = fdopen(fd, "w"); if (!f) { close(fd); return false; }
        fprintf(f, "ctrl_interface=" WPA_DIR "\nupdate_config=1\nsae_pwe=2\n");
        import_networks(iface, f); fclose(f);
    }
    pid_t child = fork();
    if (!child) {
        char pidfile[64]; snprintf(pidfile, sizeof(pidfile), WPA_DIR "/%s.pid", iface);   /* stop_supplicants() */
        char* args[] = {"/usr/sbin/wpa_supplicant", "-B", "-q", "-i", (char*)iface, "-D", "nl80211", "-c", conf, "-P", pidfile, NULL};
        char* env[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", NULL};
        umask(077); execve(args[0], args, env); _exit(127);
    }
    if (child < 0) { snprintf(why, size, "fork: %s", strerror(errno)); return false; }
    int status = child_status(child);
    for (int i = 0; i < 40; i++) { if (wpa(iface, "PING", r, sizeof(r)) && !strncmp(r, "PONG", 4)) return true; usleep(100000); }
    snprintf(why, size, "wpa_supplicant did not start (status %d)", status);
    return false;
}
static bool unhex(const char* hex, char* out, size_t size) {
    size_t n = strlen(hex); if (!n || n % 2 || n / 2 >= size) return false;
    for (size_t i = 0; i < n / 2; i++) {
        int v = 0; for (int k = 0; k < 2; k++) { char c = hex[2 * i + k]; v = v * 16 + (isdigit((unsigned char)c) ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -256); }
        if (v < 0x20 || v > 0x7E || v == '"' || v == '\\') return false;   /* printable, nothing that escapes a quoted value */
        out[i] = (char)v;
    }
    out[n / 2] = 0; return true;
}
static int saved_id(const char* iface, const char* ssid) {
    static char r[4096]; if (!wpa(iface, "LIST_NETWORKS", r, sizeof(r))) return -1;
    for (char* save = NULL, *l = strtok_r(r, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) { int id; char s[64]; if (sscanf(l, "%d\t%63[^\t]", &id, s) == 2 && !strcmp(s, ssid)) return id; }
    return -1;
}
static bool wifi_connect(const char* iface, const char* ssid, const char* security, const char* secret, char* why, size_t size) {
    bool open = !strcmp(security, "Open");
    if (!open && (!secret || strlen(secret) < 8 || strlen(secret) > 63)) { snprintf(why, size, "the password must have 8 to 63 characters"); return false; }
    if (!ensure_supplicant(iface, why, size)) return false;
    int id = saved_id(iface, ssid); char r[64], c[200];
    if (id < 0 && (!wpa(iface, "ADD_NETWORK", r, sizeof(r)) || r[0] < '0' || r[0] > '9' || (id = atoi(r)) < 0)) { snprintf(why, size, "wpa_supplicant refused a new network"); return false; }
    bool ok = true;
    snprintf(c, sizeof(c), "SET_NETWORK %d ssid \"%s\"", id, ssid); ok &= wpa_ok(iface, c);
    const char* mgmt = open ? "NONE" : !strcmp(security, "WPA3") ? "SAE" : !strcmp(security, "WPA2") ? "WPA-PSK" : "WPA-PSK SAE";
    snprintf(c, sizeof(c), "SET_NETWORK %d key_mgmt %s", id, mgmt); ok &= wpa_ok(iface, c);
    if (!open) {
        snprintf(c, sizeof(c), "SET_NETWORK %d psk \"%s\"", id, secret); ok &= wpa_ok(iface, c); wipe(c, sizeof(c));
        snprintf(c, sizeof(c), "SET_NETWORK %d ieee80211w %d", id, !strcmp(mgmt, "SAE") ? 2 : !strcmp(mgmt, "WPA-PSK SAE") ? 1 : 0); ok &= wpa_ok(iface, c);
    }
    snprintf(c, sizeof(c), "SELECT_NETWORK %d", id); ok &= wpa_ok(iface, c);
    wpa_ok(iface, "ENABLE_NETWORK all no-connect");   /* SELECT disables the others: keep them saved for auto-join */
    ok &= wpa_ok(iface, "SAVE_CONFIG");
    if (!ok) snprintf(why, size, "could not configure the network");
    return ok;
}
static bool wifi_forget(const char* iface, const char* ssid, char* why, size_t size) {
    if (!ensure_supplicant(iface, why, size)) return false;
    int id = saved_id(iface, ssid); if (id < 0) { snprintf(why, size, "not saved"); return false; }
    char c[64]; snprintf(c, sizeof(c), "REMOVE_NETWORK %d", id);
    if (!wpa_ok(iface, c) || !wpa_ok(iface, "SAVE_CONFIG")) { snprintf(why, size, "could not forget the network"); return false; }
    return true;
}
static void wifi_boot(void) {
    struct if_nameindex* list = if_nameindex();
    for (struct if_nameindex* i = list; list && i->if_index; i++) {
        if (!iface_ok(i->if_name)) continue;
        char conf[128], user[128]; snprintf(conf, sizeof(conf), WPA_CONF_FMT, i->if_name); snprintf(user, sizeof(user), USER_WPA_FMT, i->if_name);
        if (access(conf, F_OK) && access(user, F_OK)) continue;   /* nothing saved */
        char why[160]; if (!ensure_supplicant(i->if_name, why, sizeof(why))) say("[64] NETD Wi-Fi %s: %s\n", i->if_name, why);
        else say("[64] NETD Wi-Fi supplicant running on %s%s\n", i->if_name, "");
    }
    if (list) if_freenameindex(list);
}

/* ---- requests ---- */
static void reply_text(int c, const char* text) { size_t n = strlen(text); (void)!write(c, text, n); }
/* The whole request (until the client shuts down its side, or 8 KiB), within 5 s; NUL bytes refused. */
static int read_request(int c, char* buffer, size_t size) {
    size_t used = 0; struct timespec start; clock_gettime(CLOCK_MONOTONIC, &start);
    while (used + 1 < size) {
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        int left = 5000 - (int)((now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000);
        if (left <= 0) return -ETIMEDOUT;
        struct pollfd p = {c, POLLIN, 0}; int r = poll(&p, 1, left); if (r <= 0) return -ETIMEDOUT;
        ssize_t n = read(c, buffer + used, size - 1 - used);
        if (n < 0) return -errno;
        if (n == 0) break;
        if (memchr(buffer + used, 0, (size_t)n)) return -EINVAL;
        used += (size_t)n;
    }
    if (used + 1 >= size) return -E2BIG;
    buffer[used] = 0; return (int)used;
}
static char* next_line(char** cursor) {
    char* line = *cursor; if (!line || !*line) return NULL;
    char* nl = strchr(line, '\n'); if (nl) { *nl = 0; *cursor = nl + 1; } else *cursor = line + strlen(line);
    size_t n = strlen(line); if (n && line[n - 1] == '\r') line[n - 1] = 0;
    return line;
}
/* "AUTH <password>" as the next line: taken (the password stays in the request buffer, wiped afterwards) */
static const char* auth_line(char** cursor) {
    char* at = *cursor; if (!at || strncmp(at, "AUTH ", 5)) return NULL;
    char* line = next_line(cursor); return line + 5;
}
static int gate(int c, unsigned uid, const char* password, const char* what) {   /* replies itself unless authorized */
    char why[96]; int a = authorize(c, uid, password, why, sizeof(why));
    if (a == 1) return 1;
    char out[160]; snprintf(out, sizeof(out), a == 0 ? "AUTH-REQUIRED\n" : "DENIED %s\n", why); reply_text(c, out);
    printf("[64] NETD %s uid=%u -> %s", what, uid, out); fflush(stdout);
    return 0;
}
static void serve(int c) {
    static char request[REQUEST_MAX];
    struct ucred peer; socklen_t len = sizeof(peer);
    if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &peer, &len)) return;
    int got = read_request(c, request, sizeof(request));
    if (got < 0) { reply_text(c, got == -E2BIG ? "INVALID request too large\n" : got == -ETIMEDOUT ? "INVALID timeout\n" : "INVALID malformed\n");
                   printf("[64] NETD refused a request uid=%u error=%d\n", (unsigned)peer.uid, got); fflush(stdout); return; }
    char* cursor = request; char* first = next_line(&cursor);
    char out[600];
    if (!first) { reply_text(c, "INVALID empty\n"); goto done; }
    if (!strcmp(first, "PING")) { reply_text(c, "OK nexus-netd 1\n"); goto done; }
    if (!strcmp(first, "GET")) { char text[700]; netcfg_format(&current, text, sizeof(text)); reply_text(c, text); reply_text(c, "END\n"); goto done; }
    if (!strcmp(first, "APPLY")) {   /* the saved, already authorized settings once more */
        char message[200] = ""; int errors = netcfg_apply(&current, false, NULL, message, sizeof(message));
        snprintf(out, sizeof(out), "%s %s\n", errors ? "ERROR" : "OK", message); reply_text(c, out); goto done;
    }
    if (!strcmp(first, "SET")) {
        const char* password = auth_line(&cursor);
        struct netcfg next = current; bool ended = false, bad = false; char key_error[64] = "";
        for (char* line; (line = next_line(&cursor));) {
            if (!strcmp(line, "END")) { ended = true; break; }
            char* eq = strchr(line, '='); if (!eq) { bad = true; snprintf(key_error, sizeof(key_error), "line without '='"); break; }
            *eq = 0; if (!netcfg_set(&next, line, eq + 1)) { bad = true; snprintf(key_error, sizeof(key_error), "%.40s", line); break; }
        }
        char why[64];
        if (bad || !ended) { snprintf(out, sizeof(out), "INVALID %s\n", bad ? key_error : "no END"); reply_text(c, out); goto log; }
        if (netcfg_validate(&next, why, sizeof(why))) { snprintf(out, sizeof(out), "INVALID %s\n", why); reply_text(c, out); goto log; }
        if (!gate(c, peer.uid, password, "SET")) goto done;
        mkdir("/etc/nexus", 0755);
        int e = netcfg_save(&next, NETCFG_CONF);
        if (e) { snprintf(out, sizeof(out), "ERROR saving %s: %s\n", NETCFG_CONF, strerror(-e)); reply_text(c, out); goto log; }
        struct netcfg old = current; current = next;
        char message[200] = ""; int errors = netcfg_apply(&current, false, &old, message, sizeof(message));
        snprintf(out, sizeof(out), "%s %s\n", errors ? "ERROR" : "OK", message); reply_text(c, out);
    log:
        printf("[64] NETD SET uid=%u -> %s", (unsigned)peer.uid, out); fflush(stdout);
        goto done;
    }
    char verb[16], iface[IFNAMSIZ + 1], arg1[80], arg2[24], arg3[140];
    int fields = sscanf(first, "%15s %16s %79s %23s %139s", verb, iface, arg1, arg2, arg3);
    if (fields >= 2 && !strcmp(verb, "WPA")) {
        const char* command = first + 4 + strlen(iface); while (*command == ' ') command++;
        static const char* const allowed[] = {"PING", "STATUS", "SCAN_RESULTS", "LIST_NETWORKS", "SIGNAL_POLL", "SCAN"};
        bool ok = false; for (unsigned i = 0; i < sizeof(allowed) / sizeof(*allowed); i++) if (!strcmp(command, allowed[i])) ok = true;
        static char r[8192];
        if (!iface_ok(iface) || !ok) reply_text(c, "FAIL not-allowed\n");
        else if (!wpa(iface, command, r, sizeof(r))) reply_text(c, "FAIL no-supplicant\n");
        else reply_text(c, r);
        goto done;
    }
    if (fields >= 2 && !strcmp(verb, "WIFI-START")) {
        char why[160];
        if (!iface_ok(iface)) reply_text(c, "INVALID interface\n");
        else if (ensure_supplicant(iface, why, sizeof(why))) reply_text(c, "OK\n");
        else { snprintf(out, sizeof(out), "ERROR %s\n", why); reply_text(c, out); }
        goto done;
    }
    if (fields >= 3 && (!strcmp(verb, "WIFI-CONNECT") || !strcmp(verb, "WIFI-FORGET"))) {
        bool connect = verb[5] == 'C';
        char ssid[33], secret[64] = "", why[160] = "";
        const char* password = auth_line(&cursor);
        bool valid = iface_ok(iface) && unhex(arg1, ssid, sizeof(ssid));
        if (connect) valid = valid && fields >= 4 && (!strcmp(arg2, "Open") || !strcmp(arg2, "WPA2") || !strcmp(arg2, "WPA3") || !strcmp(arg2, "WPA2/WPA3")) &&
                             (fields < 5 || unhex(arg3, secret, sizeof(secret)));
        if (!valid) { reply_text(c, "INVALID wifi request\n"); printf("[64] NETD %s uid=%u -> INVALID\n", verb, (unsigned)peer.uid); fflush(stdout); goto done; }
        if (!gate(c, peer.uid, password, verb)) { wipe(secret, sizeof(secret)); goto done; }
        bool ok = connect ? wifi_connect(iface, ssid, arg2, secret[0] ? secret : NULL, why, sizeof(why)) : wifi_forget(iface, ssid, why, sizeof(why));
        wipe(secret, sizeof(secret)); wipe(arg3, sizeof(arg3));
        snprintf(out, sizeof(out), ok ? "OK\n" : "ERROR %s\n", why); reply_text(c, out);
        printf("[64] NETD %s uid=%u ssid=%s -> %s", verb, (unsigned)peer.uid, ssid, out); fflush(stdout);
        goto done;
    }
    reply_text(c, "INVALID unknown request\n");
done:
    wipe(request, sizeof(request));
}

/* Shut Down: the desktop user cannot signal root processes, so Aurora's root phase hands the services the read end of a
 * pipe whose write end only pid 1 holds (NEXUS_LIFELINE_FD, aurora_netstatus.c); end-of-file means the session is ending
 * its programs. netd then stops the system supplicants it started (wpa_supplicant -B reparents them to pid 1) and exits. */
static int lifeline_fd(void) {
    const char* v = getenv("NEXUS_LIFELINE_FD"); int fd = -1;
    if (v && *v) { char* end; long n = strtol(v, &end, 10); if (!*end && n > 2 && n < 1024 && !fcntl((int)n, F_SETFD, FD_CLOEXEC)) fd = (int)n; }
    unsetenv("NEXUS_LIFELINE_FD"); return fd;
}
static bool lifeline_ended(int fd, short revents) {
    if (fd < 0 || !revents) return false;
    char b; ssize_t n = read(fd, &b, 1); return n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN);
}
static void stop_supplicants(void) {
    DIR* d = opendir(WPA_DIR); if (!d) return;
    struct dirent* e;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name); if (n < 7 || n >= IFNAMSIZ + 4 || strcmp(e->d_name + n - 4, ".pid") || strncmp(e->d_name, "wl", 2)) continue;
        char iface[IFNAMSIZ + 4], path[128], text[32] = ""; snprintf(iface, sizeof(iface), "%.*s", (int)(n - 4), e->d_name);
        snprintf(path, sizeof(path), WPA_DIR "/%s", e->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW); if (fd >= 0) { ssize_t r = read(fd, text, sizeof(text) - 1); if (r > 0) text[r] = 0; close(fd); }
        long pid = atol(text);
        if (!wpa_ok(iface, "TERMINATE") && pid > 1) kill((pid_t)pid, SIGTERM);
        unlink(path);
        printf("[64] NETD stopped wpa_supplicant on %s\n", iface); fflush(stdout);
    }
    closedir(d);
}

int main(int argc, char** argv) {
    (void)argc; (void)argv;
    signal(SIGPIPE, SIG_IGN);
    if (geteuid() != 0) { fprintf(stderr, "nexus-netd: must run as root\n"); return 1; }
    int lifeline = lifeline_fd();
    umask(022);
    mkdir("/run", 0755);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) { perror("nexus-netd socket"); return 1; }
    struct sockaddr_un addr = {.sun_family = AF_UNIX}; snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", NETCFG_SOCKET);
    unlink(NETCFG_SOCKET);
    if (bind(s, (struct sockaddr*)&addr, sizeof(addr)) || listen(s, 32)) { perror("nexus-netd bind"); return 1; }
    if (chmod(NETCFG_SOCKET, 0666) && errno != EROFS && errno != EPERM) perror("nexus-netd chmod");   /* FAT32: no modes (kernel policy: /run sockets connectable) */
    boot_settings();
    wifi_boot();
    printf("[64] NETD READY pid=%d\n", (int)getpid()); fflush(stdout);
    for (;;) {
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        struct pollfd p[2] = {{s, POLLIN, 0}, {lifeline, POLLIN, 0}};
        if (poll(p, lifeline >= 0 ? 2 : 1, 1000) <= 0) continue;
        if (lifeline_ended(lifeline, p[1].revents)) {
            stop_supplicants(); close(s); unlink(NETCFG_SOCKET);
            puts("[64] NETD STOP (the session is shutting down)"); fflush(stdout);
            return 0;
        }
        if (!(p[0].revents & POLLIN)) continue;
        int c = accept4(s, NULL, NULL, SOCK_CLOEXEC); if (c < 0) continue;
        serve(c); close(c);
    }
}
