/* Host and NIS domain name (uname nodename/domainname): sethostname(2), setdomainname(2), /proc/sys/kernel/hostname,
 * per UTS namespace (CLONE_NEWUTS, unshare, setns through /proc/PID/ns/uts). A new namespace starts with a copy of its
 * creator's names; changing them needs CAP_SYS_ADMIN in the user namespace that owns the UTS namespace (Linux).
 * nexusd sets the host name from /etc/hostname at boot. */
#include "native.h"
#include "../../kernel/string.h"

struct uts_ns { unsigned references; uint64_t inode; struct user_namespace* owner; char hostname[65], domainname[65]; };
static struct uts_ns init_uts = {1, 0xEFFFFFFEU, NULL, "nexus", "(none)"};
static uint64_t next_inode = 0xF0300000ULL;
struct uts_ns* task_uts_ns(uint32_t tid);   /* process.c (NULL: the initial namespace) */
struct uts_ns* task_uts_current(void);
void task_uts_ns_assign(struct uts_ns* ns);
static struct uts_ns* current_uts(void) { struct uts_ns* ns = task_uts_current(); return ns ? ns : &init_uts; }
const char* uts_hostname(void) { return current_uts()->hostname; }
const char* uts_domainname(void) { return current_uts()->domainname; }
struct uts_ns* uts_ns_get(struct uts_ns* ns) { if (!ns) ns = &init_uts; ns->references++; return ns; }
void uts_ns_put(struct uts_ns* ns) {
    if (!ns || !ns->references) panic("UTS namespace reference underflow");
    if (--ns->references || ns == &init_uts) return;
    if (ns->owner) namespace_release(ns->owner);
    kfree(ns, sizeof(*ns));
}
uint64_t uts_ns_inode(struct uts_ns* ns) { return (ns ? ns : &init_uts)->inode; }
struct user_namespace* uts_ns_owner(struct uts_ns* ns) { return ns ? ns->owner : NULL; }   /* NS_GET_USERNS (proc.c); NULL: the initial one */
struct uts_ns* uts_ns_new(struct uts_ns* from, int* error) {   /* CLONE_NEWUTS: a copy owned by the caller's user namespace */
    struct uts_ns* ns = kalloc(sizeof(*ns)); if (!ns) { *error = -12; return NULL; }
    if (!from) from = &init_uts;
    *ns = *from; ns->references = 1; ns->inode = next_inode++;
    ns->owner = credentials_namespace(credentials_current()); namespace_retain(ns->owner);
    *error = 0; return ns;
}
int uts_ns_setns(struct uts_ns* ns) {   /* Linux utsns_install: CAP_SYS_ADMIN over the target and in the caller's own namespace */
    struct credentials* c = credentials_current();
    if (!credentials_capable(c, ns->owner, 21) || !credentials_capable(c, credentials_namespace(c), 21)) return -1;
    task_uts_ns_assign(ns == &init_uts ? NULL : ns); return 0;
}
int64_t uts_call(struct registers* r) {   /* 170 sethostname, 171 setdomainname */
    struct uts_ns* ns = current_uts();
    char* target = r->rax == 170 ? ns->hostname : ns->domainname;
    uint64_t length = r->rsi;
    if (length > 64) return -22;
    if (!credentials_capable(credentials_current(), ns->owner, 21)) return -1;
    if (length && !accessible(r->rdi, length, false)) return -14;
    char copy[65]; if (length && copy_from_user(copy, (const void*)r->rdi, length)) return -14;
    copy[length] = 0;
    memcpy(target, copy, length + 1);
    return 0;
}
