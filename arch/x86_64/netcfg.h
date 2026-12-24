/* Network settings engine (netcfg.c), shared by the root network service nexus-netd (nexus_netd.c) and the Aurora
 * Network panel (aurora_network.c includes netcfg.c): the settings file, strict validation, applying them over
 * rtnetlink / nfnetlink / /proc/sys/net/nexus, and the client side of nexus-netd's protocol with the polkit-style
 * authorization flow (AUTH-REQUIRED -> the Aurora authentication dialog -> retry).
 *
 * Settings (/etc/nexus/network.conf, key=value):
 *   dhcp=0|1  static4=A.B.C.D/N [GATEWAY]  slaac=0|1  static6=ADDR[/N] [GATEWAY]  dns=SERVERS,search=DOMAINS
 *   firewall=0|1  allow_tcp=PORT,PORT...
 * nexus-netd protocol on the SOCK_STREAM socket /run/nexus-netd.sock (one request per connection; see nexus_netd.c). */
#ifndef NEXUS_NETCFG_H
#define NEXUS_NETCFG_H
#include <stdbool.h>
#include <stddef.h>

#define NETCFG_CONF "/etc/nexus/network.conf"
#define NETCFG_USER_CONF "/home/nexus/.aurora/network.conf"   /* before nexus-netd: the session's own copy (FAT32). Never for root: any program of the user can write it */
#define NETCFG_SOCKET "/run/nexus-netd.sock"
#define NETCFG_ACTION "org.nexus.network.configure"
#define NETCFG_MARKER "# Managed by NexusOS Aurora Network settings"

struct netcfg { bool dhcp, firewall; char static4[64], dns[200], allow_tcp[100]; bool slaac; char static6[100]; };
void netcfg_defaults(struct netcfg* s);
bool netcfg_load_file(struct netcfg* s, const char* path);              /* false: no such file */
bool netcfg_set(struct netcfg* s, const char* key, const char* value);   /* one key=value; false: unknown key / too long */
int netcfg_validate(const struct netcfg* s, char* why, size_t size);     /* 0, or -EINVAL with the reason */
int netcfg_format(const struct netcfg* s, char* out, size_t size);       /* the file text (marker + keys) */
int netcfg_save(const struct netcfg* s, const char* path);               /* atomic replace, 0644; 0 or -errno */
/* Apply s (boot: the start-up step - a user's own /etc/nftables.conf is loaded with nft; old: the settings s replaces,
 * whose static addresses go). Returns the number of errors; message describes the last one (or success). */
int netcfg_apply(const struct netcfg* s, bool boot, const struct netcfg* old, char* message, size_t size);

/* Client side: one request to nexus-netd. Returns false when the service cannot be reached. With interactive set, an
 * "AUTH-REQUIRED" answer runs the Aurora authentication dialog for NETCFG_ACTION (aurora-app authenticate: it asks the
 * broker, which then keeps the authorization for 5 minutes) and repeats the request once. */
bool netd_available(void);
bool netd_request(const char* request, char* reply, size_t size, bool interactive, const char* app);
#endif
