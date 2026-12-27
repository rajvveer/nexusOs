/* Kernel key retention service (Linux security/keys subset): add_key(2), request_key(2), keyctl(2), and the lookup
 * dm-crypt uses for ":<size>:logon:<description>" keys (cryptsetup hands LUKS volume keys over this way).
 *
 * Key types: "user" (payload readable by its owner), "logon" (never readable from user space; description must have a
 * "<subtype>:" prefix), "keyring". Special keyrings: thread (-1) and process (-2) keyrings belong to the calling process
 * (identified by PID and start time, so a recycled PID never inherits them), session (-3) belongs to the session ID
 * (KEYCTL_JOIN_SESSION_KEYRING gives the caller a new anonymous or named one), user (-4) and user-session (-5) to the
 * UID. A key lives while a keyring links it; a process's private keyrings go with it (keyring_process_exit). Payloads are
 * wiped when keys are freed.
 * ---- kabi3 (wave 3): Linux semantics throughout ----
 * lookup_user_key (special IDs; state checks negative/revoked/expired -> ENOKEY/EKEYREVOKED/EKEYEXPIRED), and
 * key_task_permission: possessor/owner/group/other permission bytes, no capability bypass; a key is possessed when it is
 * reachable through searchable keyrings from the caller's thread, process or session keyring (special IDs are always
 * possessed). Quotas come from kernel.keys.{root_,}max{keys,bytes}. A link displaces a key of the same type and
 * description; cycles are refused (EDEADLK). request_key without an upcall: when callout_info is given and nothing is
 * found, a negative key (60 s) is linked into the destination (which needs Write) and the call fails with ENOKEY; the
 * default destination follows KEYCTL_SET_REQKEY_KEYRING (kept per process). KEYCTL_MOVE, KEYCTL_RESTRICT_KEYRING
 * (reject-all; no key type here offers a restriction scheme), KEYCTL_GET_SECURITY (no LSM: the empty label),
 * KEYCTL_SESSION_TO_PARENT, KEYCTL_CAPABILITIES; DESCRIBE and READ copy only into a buffer big enough for all of it.
 * keyctl: GET_KEYRING_ID, JOIN_SESSION_KEYRING, UPDATE, REVOKE, CHOWN, SETPERM, DESCRIBE, CLEAR, LINK, UNLINK, SEARCH,
 * READ, SET_REQKEY_KEYRING, SET_TIMEOUT, GET_SECURITY, SESSION_TO_PARENT, INVALIDATE, GET_PERSISTENT (= the user
 * keyring), RESTRICT_KEYRING, MOVE, CAPABILITIES; the rest (upcall instantiation, DH, public-key ops, notifications)
 * are EOPNOTSUPP. Graph walks visit each keyring once per depth (no exponential blow-up on hostile keyring DAGs). */
#include "native.h"
#include "../../kernel/vga.h"
#include "storage_util.h"
bool credentials_kernel_from_visible(uint32_t id, bool group, uint32_t* result);   /* credentials.c */

#define MAX_LINKS 64
#define PAYLOAD_MAX 32767
#define MAX_DEPTH 6                                       /* Linux KEYRING_SEARCH_MAX_DEPTH */
#define NEGATIVE_TIMEOUT_NS (60ULL * 1000000000ULL)       /* Linux key_negative_timeout */
enum { K_USER = 1, K_LOGON, K_KEYRING };
enum { OWNER_PROCESS = 1, OWNER_THREAD, OWNER_SESSION, OWNER_USER, OWNER_USER_SESSION };
enum { KP_VIEW = 0x01, KP_READ = 0x02, KP_WRITE = 0x04, KP_SEARCH = 0x08, KP_LINK = 0x10, KP_SETATTR = 0x20, KP_ALL = 0x3f,
       KP_DEFER = 0x100 };                                /* KP_DEFER: look up only (Linux KEY_DEFER_PERM_CHECK) */
enum { L_CREATE = 1, L_PARTIAL = 2 };                     /* Linux KEY_LOOKUP_CREATE / KEY_LOOKUP_PARTIAL */
struct key {
    int32_t serial; unsigned type; char description[256];
    uint8_t* payload; uint32_t length;
    uint32_t uid, gid, perm; uint64_t expiry; bool revoked;
    int32_t links[MAX_LINKS]; unsigned link_count;      /* keyrings: their members */
    unsigned owner_kind; uint64_t owner_id, owner_stamp;  /* special keyrings: whose they are */
    unsigned referenced;                                  /* links to this key from keyrings (+ temporary pins) */
    bool negative, restricted, dying;                     /* negatively instantiated; reject-all restriction; being freed */
    uint64_t alias_session;                               /* a second session this session keyring serves */
    uint32_t seen; unsigned seen_depth;                   /* graph walk generation and the depth it was seen at */
};
/* The table grows: a user's quota bounds what he adds, but every process may have two keyrings of its own besides, so a
 * fixed size would let a few users leave none for the others. */
static struct key *first_keys[1024], *first_serials[1024], **keys = first_keys;
static struct key** by_serial = first_serials;            /* serial & (MAX_KEYS - 1) -> key: find() fast path */
static unsigned key_slots = 1024, key_count;              /* a power of two */
#define MAX_KEYS key_slots
static int32_t next_serial = 0x10000;
static uint32_t walk_generation;
static struct key* find(int32_t serial) {
    struct key* hint = by_serial[(uint32_t)serial & (MAX_KEYS - 1)];
    if (hint && hint->serial == serial) return hint;
    for (unsigned i = 0; i < MAX_KEYS; i++) if (keys[i] && keys[i]->serial == serial) return keys[i];
    return NULL;
}
static bool expired(const struct key* k) { return k->revoked || (k->expiry && native_realtime_ns() >= k->expiry); }
static void walk_begin(void) { if (!++walk_generation) walk_generation = 1; }
static bool walk_visit(struct key* k, unsigned depth) {   /* false: already walked at this depth or shallower */
    if (k->seen == walk_generation && k->seen_depth <= depth) return false;
    k->seen = walk_generation; k->seen_depth = depth; return true;
}
static void wipe_free(struct key* k) {
    for (unsigned i = 0; i < MAX_KEYS; i++) if (keys[i] == k) keys[i] = NULL;
    if (by_serial[(uint32_t)k->serial & (MAX_KEYS - 1)] == k) by_serial[(uint32_t)k->serial & (MAX_KEYS - 1)] = NULL;
    if (k->payload) { memset(k->payload, 0, k->length); arena_free((uint64_t)k->payload, (k->length + 4095) / 4096 * 4096); }
    memset(k, 0, sizeof(*k)); arena_free((uint64_t)k, sizeof(*k));
    if (--key_count || keys == first_keys) return;
    arena_free((uint64_t)keys, key_slots * sizeof(*keys)); arena_free((uint64_t)by_serial, key_slots * sizeof(*keys));   /* all gone: the small table again */
    keys = first_keys; by_serial = first_serials; key_slots = 1024;
    memset(first_keys, 0, sizeof(first_keys)); memset(first_serials, 0, sizeof(first_serials));
}
static void unlink_member(struct key* ring, unsigned index);
static void drop(struct key* k) {   /* a link (or pin) went: free it when nothing links it and it is not someone's special keyring */
    if (k->referenced) k->referenced--;
    if (k->referenced || k->owner_kind || k->dying) return;
    k->dying = true;
    if (k->type == K_KEYRING) while (k->link_count) unlink_member(k, k->link_count - 1);
    wipe_free(k);
}
static void unlink_member(struct key* ring, unsigned index) {
    struct key* member = find(ring->links[index]);
    ring->links[index] = ring->links[--ring->link_count];
    if (member) drop(member);
}
/* A copy of a table, twice as big (arena_alloc: zeroed); `first`: the static one that it began as. NULL: no memory. */
static void* table_grow(void* table, const void* first, uint64_t bytes) {
    void* more = (void*)arena_alloc(2 * bytes); if (!more) return NULL;
    memcpy(more, table, bytes); if (table != first) arena_free((uint64_t)table, bytes);
    return more;
}
static bool keys_grow(void) {
    uint64_t bytes = key_slots * sizeof(*keys);
    if (key_slots >= memory_total_pages() / 16) return false;   /* (a key takes a page) */
    struct key** serials = (void*)arena_alloc(2 * bytes); if (!serials) return false;
    struct key** more = table_grow(keys, first_keys, bytes); if (!more) { arena_free((uint64_t)serials, 2 * bytes); return false; }
    if (by_serial != first_serials) arena_free((uint64_t)by_serial, bytes);
    keys = more; by_serial = serials; key_slots *= 2;
    for (unsigned i = 0; i < key_slots; i++) if (keys[i]) by_serial[(uint32_t)keys[i]->serial & (key_slots - 1)] = keys[i];
    return true;
}
static struct key* new_key(unsigned type, const char* description, const uint8_t* payload, uint32_t length) {
    unsigned slot = 0; while (slot < MAX_KEYS && keys[slot]) slot++;
    if (slot == MAX_KEYS && !keys_grow()) return NULL;
    struct key* k = (void*)arena_alloc(sizeof(*k)); if (!k) return NULL;
    memset(k, 0, sizeof(*k));
    if (length) {
        k->payload = (void*)arena_alloc((length + 4095) / 4096 * 4096);
        if (!k->payload) { arena_free((uint64_t)k, sizeof(*k)); return NULL; }
        memcpy(k->payload, payload, length); k->length = length;
    }
    do { k->serial = next_serial; next_serial = next_serial == 0x7FFFFFFF ? 0x10000 : next_serial + 1; } while (find(k->serial));   /* keyrings name their keys by it: never one in use */
    k->type = type; strncpy(k->description, description, 255);
    struct credentials* who = credentials_current();
    k->uid = credentials_kernel_id(who, false, 3); k->gid = credentials_kernel_id(who, true, 3);   /* fsuid/fsgid (Linux) */
    /* Linux key_create_or_update default: possessor view/search/link/setattr (+read if the type reads, +write if it updates), owner view */
    k->perm = type == K_LOGON ? 0x3d010000 : 0x3f010000;
    keys[slot] = k; key_count++; by_serial[(uint32_t)k->serial & (MAX_KEYS - 1)] = k; return k;
}
/* Keyring graph: is target reachable from ring? 0, -EDEADLK, or -ELOOP when a path is deeper than Linux allows. */
static int contains(struct key* ring, const struct key* target, unsigned depth) {
    if (depth >= MAX_DEPTH) return -40;
    if (!walk_visit(ring, depth)) return 0;
    for (unsigned i = 0; i < ring->link_count; i++) {
        struct key* k = find(ring->links[i]);
        if (!k || k->type != K_KEYRING) continue;
        if (k == target) return -35;
        int e = contains(k, target, depth + 1); if (e) return e;
    }
    return 0;
}
/* Link k into ring (Linux key_link): the reject-all restriction (EPERM), a key of the same type and description is
 * displaced (EEXIST instead when exclusive, for KEYCTL_MOVE_EXCL), no cycles (EDEADLK), a full keyring is EDQUOT. */
static int link_key(struct key* ring, struct key* k, bool exclusive) {
    if (ring->type != K_KEYRING) return -20;
    if (ring->restricted) return -1;
    int displaced = -1;
    for (unsigned i = 0; i < ring->link_count; i++) {
        if (ring->links[i] == k->serial) return exclusive ? -17 : 0;
        struct key* m = find(ring->links[i]);
        if (m && m->type == k->type && !strcmp(m->description, k->description)) displaced = (int)i;
    }
    if (displaced >= 0 && exclusive) return -17;
    if (k->type == K_KEYRING) {
        if (k == ring) return -35;
        walk_begin(); int e = contains(k, ring, 0); if (e) return e;
    }
    if (displaced < 0 && ring->link_count == MAX_LINKS) return -122;
    k->referenced++;
    if (displaced >= 0) { struct key* old = find(ring->links[displaced]); ring->links[displaced] = k->serial; if (old) drop(old); }
    else ring->links[ring->link_count++] = k->serial;
    return 0;
}
/* The calling process's identity: PID and start time. */
static void process_identity(uint64_t* id, uint64_t* stamp, uint64_t* session) {
    struct task_info info; uint32_t tid = task_tid();
    if (!task_info(tid, false, &info)) { *id = tid; *stamp = 0; *session = 0; return; }
    *id = info.pid; *stamp = info.start_ns; *session = info.session;
}
static struct key* special(int32_t id, bool create) {
    uint64_t pid, stamp, session; process_identity(&pid, &stamp, &session);
    uint32_t uid = credentials_kernel_id(credentials_current(), false, 1);
    unsigned kind; uint64_t owner; uint64_t owner_stamp = 0;
    switch (id) {
    case -1: kind = OWNER_THREAD; owner = pid; owner_stamp = stamp; break;   /* one keyring per process for its threads */
    case -2: kind = OWNER_PROCESS; owner = pid; owner_stamp = stamp; break;
    case -3: kind = OWNER_SESSION; owner = session; break;
    case -4: kind = OWNER_USER; owner = uid; break;
    case -5: kind = OWNER_USER_SESSION; owner = uid; break;
    default: return NULL;
    }
    for (unsigned i = 0; i < MAX_KEYS; i++) {
        struct key* k = keys[i];
        if (k && k->owner_kind == kind && k->owner_id == owner && k->owner_stamp == owner_stamp && !k->revoked) return k;
        if (k && kind == OWNER_SESSION && owner && k->owner_kind == OWNER_SESSION && k->alias_session == owner && !k->revoked) return k;
    }
    if (kind == OWNER_SESSION) {   /* no session keyring yet: the user-session keyring stands in (Linux) */
        struct key* user_session = special(-5, create);
        if (user_session) return user_session;
    }
    if (!create && kind != OWNER_USER && kind != OWNER_USER_SESSION) return NULL;
    char name[64];
    strcpy(name, kind == OWNER_THREAD ? "_tid" : kind == OWNER_PROCESS ? "_pid" : kind == OWNER_SESSION ? "_ses" : kind == OWNER_USER ? "_uid." : "_uid_ses.");
    if (kind == OWNER_USER || kind == OWNER_USER_SESSION) append_u64(name, credentials_visible_id(uid, false));
    struct key* k = new_key(K_KEYRING, name, NULL, 0); if (!k) return NULL;
    k->owner_kind = kind; k->owner_id = owner; k->owner_stamp = owner_stamp;
    /* Linux: thread/process keyrings possessor-all + owner view; user keyrings (possessor-all but setattr) + owner-all */
    k->perm = kind == OWNER_USER || kind == OWNER_USER_SESSION ? 0x1f3f0000 : 0x3f010000;
    if (kind == OWNER_USER_SESSION) {   /* Linux look_up_user_keyrings: the user-session keyring links the user keyring */
        struct key* user = special(-4, true);
        if (user) link_key(k, user, false);
    }
    return k;
}
/* Linux key_task_permission: owner, else group (if the key grants group bits), else other; possession adds the
 * possessor byte. No capability overrides it. */
static bool allowed(const struct key* k, bool possessed, unsigned need) {
    if (need & KP_DEFER) return true;
    struct credentials* c = credentials_current();
    uint32_t kperm;
    if (k->uid == credentials_kernel_id(c, false, 3)) kperm = k->perm >> 16;
    else if ((k->perm & 0x3f00) && credentials_in_group(c, k->gid, false)) kperm = k->perm >> 8;
    else kperm = k->perm;
    if (possessed) kperm |= k->perm >> 24;
    return (kperm & need & KP_ALL) == need;
}
static int key_state(const struct key* k, bool partial) {   /* Linux key_validate (+ the negative state for a full lookup) */
    if (!partial && k->negative) return -126;
    if (k->revoked) return -128;
    if (k->expiry && native_realtime_ns() >= k->expiry) return -127;
    return 0;
}
static bool reaches(struct key* ring, const struct key* target, unsigned depth) {   /* through searchable keyrings */
    if (depth > MAX_DEPTH || !walk_visit(ring, depth)) return false;
    for (unsigned i = 0; i < ring->link_count; i++) if (ring->links[i] == target->serial) return allowed(target, true, KP_SEARCH);
    for (unsigned i = 0; i < ring->link_count; i++) {
        struct key* k = find(ring->links[i]);
        if (k && k->type == K_KEYRING && !expired(k) && allowed(k, true, KP_SEARCH) && reaches(k, target, depth + 1)) return true;
    }
    return false;
}
static bool possessed(struct key* const rings[3], const struct key* k) {
    walk_begin();
    for (unsigned i = 0; i < 3; i++) {
        if (!rings[i] || expired(rings[i]) || !allowed(rings[i], true, KP_SEARCH)) continue;
        if (rings[i] == k || reaches(rings[i], k, 0)) return true;
    }
    return false;
}
/* Linux lookup_user_key: the key (special IDs created when L_CREATE; the session and user ones always exist), its
 * state (L_PARTIAL: revoked/expired only) and the permission need; *held says whether the caller possesses it. */
static struct key* lookup(int32_t id, unsigned flags, unsigned need, int64_t* error, bool* held) {
    struct key* k; bool mine = true;
    if (id == 0 || id < -8 || id == -6) { *error = -22; return NULL; }   /* group keyrings: unsupported in Linux too */
    if (id == -7 || id == -8) { *error = -126; return NULL; }            /* no request-key authorisation here */
    if (id < 0) {
        k = special(id, (flags & L_CREATE) != 0);
        if (!k) { *error = id == -1 || id == -2 ? -126 : -12; return NULL; }
    } else {
        struct key* rings[3] = { special(-1, false), special(-2, false), special(-3, false) };
        k = find(id);
        if (!k) { *error = -126; return NULL; }
        mine = possessed(rings, k);
    }
    if (!(need & KP_DEFER)) {
        int state = key_state(k, (flags & L_PARTIAL) != 0);
        if (state) { *error = state; return NULL; }
        if (!allowed(k, mine, need)) { *error = -13; return NULL; }
    }
    if (held) *held = mine;
    return k;
}
static int type_of(const char* name) { return !strcmp(name, "user") ? K_USER : !strcmp(name, "logon") ? K_LOGON : !strcmp(name, "keyring") ? K_KEYRING : 0; }
static const char* type_name(unsigned type) { return type == K_USER ? "user" : type == K_LOGON ? "logon" : "keyring"; }
static struct key* search(struct key* ring, unsigned type, const char* description, unsigned depth) {   /* kernel: no permissions */
    if (!ring || depth > MAX_DEPTH || expired(ring) || !walk_visit(ring, depth)) return NULL;
    for (unsigned i = 0; i < ring->link_count; i++) {
        struct key* k = find(ring->links[i]);
        if (!k || expired(k) || k->negative) continue;
        if (k->type == type && !strcmp(k->description, description)) return k;
    }
    for (unsigned i = 0; i < ring->link_count; i++) {
        struct key* k = find(ring->links[i]);
        if (k && k->type == K_KEYRING) { struct key* found = search(k, type, description, depth + 1); if (found) return found; }
    }
    return NULL;
}
static struct key* search_process(unsigned type, const char* description) {   /* thread, process, session, user keyrings */
    struct key* rings[4] = { special(-1, false), special(-2, false), special(-3, false), special(-4, false) };
    walk_begin();
    for (unsigned i = 0; i < 4; i++) { struct key* k = search(rings[i], type, description, 0); if (k) return k; }
    return NULL;
}
/* Linux keyring_search: matches and nested keyrings need Search (possession carries down from the starting keyring);
 * an invalid match (negative, revoked, expired, not searchable) is skipped and remembered in *error. */
static struct key* search_checked(struct key* ring, bool held, unsigned type, const char* description, unsigned depth, int* error) {
    if (depth > MAX_DEPTH || !walk_visit(ring, depth)) return NULL;
    for (unsigned i = 0; i < ring->link_count; i++) {
        struct key* k = find(ring->links[i]);
        if (!k || k->type != type || strcmp(k->description, description)) continue;
        if (!allowed(k, held, KP_SEARCH)) { *error = -13; continue; }
        int state = key_state(k, false); if (state) { *error = state; continue; }
        return k;
    }
    for (unsigned i = 0; i < ring->link_count; i++) {
        struct key* k = find(ring->links[i]);
        if (!k || k->type != K_KEYRING || expired(k) || !allowed(k, held, KP_SEARCH)) continue;
        struct key* found = search_checked(k, held, type, description, depth + 1, error); if (found) return found;
    }
    return NULL;
}
static struct key* search_process_checked(unsigned type, const char* description, bool* negative) {
    struct key* rings[3] = { special(-1, false), special(-2, false), special(-3, false) };
    walk_begin();
    for (unsigned i = 0; i < 3; i++) {
        if (!rings[i] || expired(rings[i]) || !allowed(rings[i], true, KP_SEARCH)) continue;
        int error = 0; struct key* k = search_checked(rings[i], true, type, description, 0, &error);
        if (k) return k;
        if (error == -126) *negative = true;
    }
    return NULL;
}
/* dm.c: the payload of a logon/user key the current process can reach; its length, or -ENOKEY/-EKEYREVOKED. */
int keyring_lookup(const char* type_text, const char* description, uint8_t* out, unsigned capacity) {
    int type = type_of(type_text); if (type != K_LOGON && type != K_USER) return -22;
    struct key* k = search_process((unsigned)type, description);
    if (!k) return -126;
    if (k->revoked) return -128;
    if (k->length > capacity) return -22;
    memcpy(out, k->payload, k->length); return (int)k->length;
}

static int copy_string(uint64_t address, char* out, unsigned capacity) {
    for (unsigned i = 0; i < capacity; i++) {
        if (!accessible(address + i, 1, false)) return -14;
        out[i] = (char)uget8(address + i);
        if (!out[i]) return 0;
    }
    return -22;
}
static int check_string(uint64_t address, unsigned capacity) {   /* a NUL-terminated user string nobody reads further */
    for (unsigned i = 0; i < capacity; i++) {
        if (!accessible(address + i, 1, false)) return -14;
        if (!uget8(address + i)) return 0;
    }
    return -22;
}
static int copy_type(uint64_t address, char* out) {   /* Linux key_get_type_from_user (32 bytes; "." types are internal) */
    int e = copy_string(address, out, 32); if (e) return e;
    if (!out[0]) return -22;
    return out[0] == '.' ? -1 : 0;
}
static bool quota_ok(uint32_t uid, uint64_t extra_bytes) {   /* Linux key quotas: kernel.keys.{root_,}max{keys,bytes} */
    bool root = uid == 0;
    int64_t max_keys = kabi3_knob(root ? "sys/kernel/keys/root_maxkeys" : "sys/kernel/keys/maxkeys");
    int64_t max_bytes = kabi3_knob(root ? "sys/kernel/keys/root_maxbytes" : "sys/kernel/keys/maxbytes");
    if (max_keys < 0) max_keys = root ? 1000000 : 200;
    if (max_bytes < 0) max_bytes = root ? 25000000 : 20000;
    uint64_t count = 0, bytes = extra_bytes;
    for (unsigned i = 0; i < MAX_KEYS; i++)
        if (keys[i] && keys[i]->uid == uid && !keys[i]->owner_kind) { count++; bytes += strlen(keys[i]->description) + keys[i]->length; }
    return count < (uint64_t)max_keys && bytes <= (uint64_t)max_bytes;
}
static int replace_payload(struct key* k, uint64_t address, uint64_t length) {   /* the user's bytes become k's payload */
    uint8_t* fresh = length ? (void*)arena_alloc((length + 4095) / 4096 * 4096) : NULL;
    if (length && !fresh) return -12;
    if (length && copy_from_user(fresh, (const void*)address, length)) {
        memset(fresh, 0, length); arena_free((uint64_t)fresh, (length + 4095) / 4096 * 4096); return -14;
    }
    if (k->payload) { memset(k->payload, 0, k->length); arena_free((uint64_t)k->payload, (k->length + 4095) / 4096 * 4096); }
    k->payload = fresh; k->length = (uint32_t)length; return 0;
}
static int64_t add_key(struct registers* r) {   /* Linux order: lengths, type, description, payload, keyring, type checks */
    uint64_t length = r->r10;
    if (length > 1024 * 1024 - 1) return -22;
    char type_text[32], description[256] = "";
    int64_t e = copy_type(r->rdi, type_text); if (e) return e;
    if (r->rsi && (e = copy_string(r->rsi, description, sizeof(description)))) return e;
    if (description[0] == '.' && !strcmp(type_text, "keyring")) return -1;   /* "." keyrings are the kernel's */
    if (length && !accessible(r->rdx, length, false)) return -14;
    bool held = false; struct key* ring = lookup((int32_t)r->r8, L_CREATE, KP_WRITE, &e, &held); if (!ring) return e;
    int type = type_of(type_text); if (!type) return -19;
    if (!description[0]) return -22;
    if (ring->type != K_KEYRING) return -20;
    if (type == K_KEYRING ? length != 0 : (length == 0 || length > PAYLOAD_MAX)) return -22;
    if (type == K_LOGON) { const char* colon = s_strchr(description, ':'); if (!colon || colon == description) return -22; }
    if (ring->restricted) return -1;
    for (unsigned i = 0; type != K_KEYRING && i < ring->link_count; i++) {   /* same type and description: updated in place */
        struct key* k = find(ring->links[i]);
        if (!k || k->type != (unsigned)type || strcmp(k->description, description) || k->revoked) continue;
        if (!allowed(k, held, KP_WRITE)) return -13;
        if (length > k->length && !k->owner_kind && !quota_ok(k->uid, length - k->length)) return -122;
        if ((e = replace_payload(k, r->rdx, length))) return e;
        if (k->negative) { k->negative = false; k->expiry = 0; }   /* a negative key becomes positive (Linux __key_update) */
        return k->serial;
    }
    if (!quota_ok(credentials_kernel_id(credentials_current(), false, 3), strlen(description) + length)) return -122;   /* EDQUOT */
    struct key* k = new_key((unsigned)type, description, NULL, 0);
    if (!k) return -122;
    if ((e = replace_payload(k, r->rdx, length))) { wipe_free(k); return e; }
    if ((e = link_key(ring, k, false))) { wipe_free(k); return e; }
    return k->serial;
}
/* The request-key default keyring (KEYCTL_SET_REQKEY_KEYRING), per process (Linux keeps it in the credentials). */
struct reqkey_choice { uint64_t pid, stamp; int value; };
static struct reqkey_choice first_choices[64], *reqkey_choices = first_choices; static unsigned reqkey_slots = 64;   /* grows */
#define REQKEY_SLOTS reqkey_slots
static int reqkey_get(void) {
    uint64_t pid, stamp, session; process_identity(&pid, &stamp, &session);
    for (unsigned i = 0; i < REQKEY_SLOTS; i++)
        if (reqkey_choices[i].value && reqkey_choices[i].pid == pid && reqkey_choices[i].stamp == stamp) return reqkey_choices[i].value;
    return 0;
}
static bool reqkey_set(int value) {
    uint64_t pid, stamp, session; process_identity(&pid, &stamp, &session);
    struct reqkey_choice* free_slot = NULL;
    for (unsigned i = 0; i < REQKEY_SLOTS; i++) {
        struct reqkey_choice* c = &reqkey_choices[i];
        if (c->value && c->pid == pid && c->stamp == stamp) { c->value = value; return true; }
        if (!free_slot && !c->value) free_slot = c;   /* (keyring_process_exit empties them) */
    }
    if (!value) return true;
    if (!free_slot) {
        struct reqkey_choice* more = table_grow(reqkey_choices, first_choices, reqkey_slots * sizeof(*reqkey_choices)); if (!more) return false;
        reqkey_choices = more; free_slot = &more[reqkey_slots]; reqkey_slots *= 2;
    }
    *free_slot = (struct reqkey_choice){pid, stamp, value}; return true;
}
static void reqkey_shrink(void) {
    if (reqkey_choices == first_choices) return;
    for (unsigned i = 0; i < REQKEY_SLOTS; i++) if (reqkey_choices[i].value) return;
    arena_free((uint64_t)reqkey_choices, reqkey_slots * sizeof(*reqkey_choices)); reqkey_choices = first_choices; reqkey_slots = 64;
    memset(first_choices, 0, sizeof(first_choices));
}
static struct key* reqkey_destination(void) {   /* Linux construct_get_dest_keyring */
    int choice = reqkey_get(); struct key* k;
    if (choice == 4) return special(-4, true);
    if (choice == 5) return special(-5, true);
    if ((choice == 0 || choice == 1 || choice == 7) && (k = special(-1, false))) return k;
    if (choice != 3 && (k = special(-2, false))) return k;
    if ((k = special(-3, false))) return k;
    return special(-5, true);
}
static int64_t request_key(struct registers* r) {
    char type_text[32], description[256];
    int64_t e = copy_type(r->rdi, type_text); if (e) return e;
    if ((e = copy_string(r->rsi, description, sizeof(description)))) return e;
    if (r->rdx && (e = check_string(r->rdx, 4096))) return e;   /* callout_info (no upcall would read it) */
    struct key* dest = NULL;
    if ((int32_t)r->r10 && !(dest = lookup((int32_t)r->r10, L_CREATE, KP_WRITE, &e, NULL))) return e;
    int type = type_of(type_text); if (!type) return -19;
    bool negative = false;
    struct key* k = search_process_checked((unsigned)type, description, &negative);
    if (k) {
        if (dest && (e = link_key(dest, k, false))) return e;
        return k->serial;
    }
    if (!r->rdx || negative) return -126;
    /* Construction: there is no /sbin/request-key upcall, so the key is negated at once - linked into the destination
     * keyring for 60 s, the call failing with ENOKEY (Linux with a missing or declining request-key). */
    if (type == K_LOGON) { const char* colon = s_strchr(description, ':'); if (!colon || colon == description) return -22; }
    if (!dest && !(dest = reqkey_destination())) return -126;
    if (!allowed(dest, true, KP_WRITE)) return -13;   /* joining a keyring needs only Search: Write is checked here */
    if (dest->type != K_KEYRING) return -20;
    if (!quota_ok(credentials_kernel_id(credentials_current(), false, 3), strlen(description))) return -122;
    struct key* n = new_key((unsigned)type, description, NULL, 0); if (!n) return -122;
    n->negative = true; n->expiry = native_realtime_ns() + NEGATIVE_TIMEOUT_NS;
    if ((e = link_key(dest, n, false))) { wipe_free(n); return e; }
    return -126;
}
static void session_release(uint64_t session, struct key* keep) {   /* the session's current keyring stops serving it */
    for (unsigned i = 0; i < MAX_KEYS; i++) {
        struct key* k = keys[i];
        if (!k || k == keep || k->owner_kind != OWNER_SESSION) continue;
        if (k->alias_session == session) k->alias_session = 0;
        if (k->owner_id == session) {
            if (k->alias_session) { k->owner_id = k->alias_session; k->alias_session = 0; continue; }   /* still serves its alias */
            k->owner_kind = 0; k->referenced++; drop(k);
        }
    }
}
static int64_t keyctl(struct registers* r) {
    uint64_t op = r->rdi; int32_t id = (int32_t)r->rsi; int64_t e = 0; bool held = false; struct key* k;
    switch (op) {
    case 0: k = lookup(id, r->rdx ? L_CREATE : 0, KP_SEARCH, &e, NULL); return k ? k->serial : e;   /* GET_KEYRING_ID */
    case 1: {   /* JOIN_SESSION_KEYRING: a new session keyring for this session ID */
        char name[256] = "_ses";
        if (r->rsi) { int error = copy_string(r->rsi, name, sizeof(name)); if (error) return error; if (name[0] == '.') return -1; }
        uint64_t pid, stamp, session; process_identity(&pid, &stamp, &session);
        if (!quota_ok(credentials_kernel_id(credentials_current(), false, 3), strlen(name))) return -122;
        session_release(session, NULL);
        k = new_key(K_KEYRING, name, NULL, 0); if (!k) return -122;
        k->owner_kind = OWNER_SESSION; k->owner_id = session;
        k->perm = 0x3f130000;   /* Linux: possessor-all, owner view/read/link */
        return k->serial;
    }
    case 2: {   /* UPDATE (payload first, as Linux: at most a page) */
        uint64_t length = r->r10; if (length > 4096) return -22;
        if (length && !accessible(r->rdx, length, false)) return -14;
        if (!(k = lookup(id, 0, KP_WRITE, &e, NULL))) return e;
        if (k->type == K_KEYRING) return -95;
        if (!length) return -22;
        if (length > k->length && !k->owner_kind && !quota_ok(k->uid, length - k->length)) return -122;
        return replace_payload(k, r->rdx, length);
    }
    case 3:   /* REVOKE: Write, or failing that Setattr */
        if (!(k = lookup(id, 0, KP_WRITE, &e, NULL)) && e == -13) k = lookup(id, 0, KP_SETATTR, &e, NULL);
        if (!k) return e;
        k->revoked = true; if (k->payload) memset(k->payload, 0, k->length); return 0;
    case 4: {   /* CHOWN: another UID, or a group the caller is not in, needs CAP_SYS_ADMIN */
        int32_t user = (int32_t)r->rdx, group = (int32_t)r->r10; uint32_t uid = 0, gid = 0;
        if (user != -1 && !credentials_kernel_from_visible((uint32_t)user, false, &uid)) return -22;
        if (group != -1 && !credentials_kernel_from_visible((uint32_t)group, true, &gid)) return -22;
        if (user == -1 && group == -1) return 0;
        if (!(k = lookup(id, L_CREATE | L_PARTIAL, KP_SETATTR, &e, NULL))) return e;
        bool privileged = (user != -1 && uid != k->uid) || (group != -1 && gid != k->gid && !credentials_in_group(credentials_current(), gid, false));
        if (privileged && !credentials_capable(credentials_current(), NULL, 21)) return -13;
        if (user != -1 && uid != k->uid && !k->owner_kind && !quota_ok(uid, strlen(k->description) + k->length)) return -122;
        if (user != -1) k->uid = uid;
        if (group != -1) k->gid = gid;
        return 0;
    }
    case 5:   /* SETPERM: the owner or CAP_SYS_ADMIN */
        if ((uint32_t)r->rdx & ~0x3f3f3f3fU) return -22;
        if (!(k = lookup(id, L_CREATE | L_PARTIAL, KP_SETATTR, &e, NULL))) return e;
        if (k->uid != credentials_kernel_id(credentials_current(), false, 3) && !credentials_capable(credentials_current(), NULL, 21)) return -13;
        k->perm = (uint32_t)r->rdx; return 0;
    case 6: {   /* DESCRIBE: "type;uid;gid;perm;description", copied only when it all fits */
        if (!(k = lookup(id, L_PARTIAL, KP_VIEW, &e, NULL))) return e;
        char text[400]; strcpy(text, type_name(k->type)); strcat(text, ";"); append_u64(text, credentials_visible_id(k->uid, false));
        strcat(text, ";"); append_u64(text, credentials_visible_id(k->gid, true)); strcat(text, ";"); append_hex(text, k->perm, 8);
        strcat(text, ";"); strcat(text, k->description);
        uint64_t length = strlen(text) + 1;
        if (r->rdx && r->r10 >= length && copy_to_user((void*)r->rdx, text, length)) return -14;
        return (int64_t)length;
    }
    case 7:   /* CLEAR */
        if (!(k = lookup(id, L_CREATE, KP_WRITE, &e, NULL))) return e;
        if (k->type != K_KEYRING) return -20;
        while (k->link_count) unlink_member(k, k->link_count - 1);
        return 0;
    case 8: {   /* LINK key into keyring */
        if (!(k = lookup(id, L_CREATE, KP_LINK, &e, NULL))) return e;
        struct key* ring = lookup((int32_t)r->rdx, L_CREATE, KP_WRITE, &e, NULL); if (!ring) return e;
        return link_key(ring, k, false);
    }
    case 9: {   /* UNLINK (the key itself needs nothing) */
        struct key* ring = lookup((int32_t)r->rdx, 0, KP_WRITE, &e, NULL); if (!ring) return e;
        if (!(k = lookup(id, L_PARTIAL, KP_DEFER, &e, NULL))) return e;
        if (ring->type != K_KEYRING) return -20;
        for (unsigned i = 0; i < ring->link_count; i++) if (ring->links[i] == k->serial) { unlink_member(ring, i); return 0; }
        return -2;
    }
    case 10: {   /* SEARCH ring type description dest */
        char type_text[32], description[256];
        int error = copy_type(r->rdx, type_text); if (error) return error;
        if ((error = copy_string(r->r10, description, sizeof(description)))) return error;
        struct key* ring = lookup(id, 0, KP_SEARCH, &e, &held); if (!ring) return e;
        struct key* dest = NULL;
        if ((int32_t)r->r8 && !(dest = lookup((int32_t)r->r8, L_CREATE, KP_WRITE, &e, NULL))) return e;
        int type = type_of(type_text); if (!type) return -126;   /* Linux key_type_lookup: ENOKEY */
        if (ring->type != K_KEYRING) return -20;
        error = -126; walk_begin();
        struct key* found = search_checked(ring, held, (unsigned)type, description, 0, &error);
        if (!found) return error;
        if (dest) { if (!allowed(found, held, KP_LINK)) return -13; if ((error = link_key(dest, found, false))) return error; }
        return found->serial;
    }
    case 11: {   /* READ: possession stands in for Read; copied only when it all fits */
        if (!(k = lookup(id, 0, KP_DEFER, &e, &held))) return e;
        if (k->negative) return -126;
        if (k->type == K_LOGON) return -95;
        if (!allowed(k, held, KP_READ) && !held) return -13;
        int state = key_state(k, true); if (state) return state;
        uint64_t length = k->type == K_KEYRING ? k->link_count * 4ULL : k->length;
        if (r->rdx && length && r->r10 >= length) {
            if (k->type == K_KEYRING) { if (copy_to_user((void*)r->rdx, k->links, length)) return -14; }
            else if (copy_to_user((void*)r->rdx, k->payload, length)) return -14;
        }
        return (int64_t)length;
    }
    case 14: {   /* SET_REQKEY_KEYRING: the old setting */
        int value = (int)r->rsi, old = reqkey_get();
        switch (value) {
        case -1: return old;                                          /* NO_CHANGE */
        case 1: if (!special(-1, true)) return -12; break;           /* thread keyring, kept if it exists (CVE-2017-7472) */
        case 2: if (!special(-2, true)) return -12; break;
        case 0: case 3: case 4: case 5: case 7: break;
        default: return -22;                                          /* group (6) and unknown */
        }
        return reqkey_set(value) ? old : -12;
    }
    case 15:   /* SET_TIMEOUT (seconds; 0 = none) */
        if (!(k = lookup(id, L_CREATE | L_PARTIAL, KP_SETATTR, &e, NULL))) return e;
        k->expiry = r->rdx ? native_realtime_ns() + r->rdx * 1000000000ULL : 0; return 0;
    case 17:   /* GET_SECURITY: no LSM labels keys, so "" (any lookup failure: ENOKEY, there is no authorisation key) */
        if (!lookup(id, L_PARTIAL, KP_VIEW, &e, NULL)) return -126;
        if (r->rdx && r->r10 && copy_to_user((void*)r->rdx, "", 1)) return -14;
        return 1;
    case 18: {   /* SESSION_TO_PARENT: the parent gets this session keyring */
        struct key* mine = lookup(-3, 0, KP_LINK, &e, NULL); if (!mine) return e;
        struct task_info self, parent;
        if (!task_info(task_tid(), false, &self) || !task_info(self.ppid, false, &parent) || parent.pid <= 1) return -1;
        if (parent.threads > 1) return -1;                            /* Linux: a single-threaded parent only */
        if (parent.session == self.session) return 0;                 /* session keyrings are per session: already shared */
        struct credentials* c = credentials_current();
        uint32_t euid = credentials_visible_id(credentials_kernel_id(c, false, 1), false);
        uint32_t egid = credentials_visible_id(credentials_kernel_id(c, true, 1), true);
        for (unsigned i = 0; i < 3; i++) if (parent.uid[i] != euid || parent.gid[i] != egid) return -1;
        if (mine->uid != credentials_kernel_id(c, false, 1)) return -1;
        session_release(parent.session, mine);
        if (mine->owner_kind == OWNER_SESSION) mine->alias_session = parent.session;   /* (else the user-session fallback serves both) */
        return 0;
    }
    case 21: {   /* INVALIDATE: gone from every keyring (k may be freed by the last unlink) */
        if (!(k = lookup(id, 0, KP_SEARCH, &e, NULL))) return e;
        int32_t serial = k->serial; k->revoked = true;
        for (unsigned i = 0; i < MAX_KEYS; i++) {
            struct key* ring = keys[i]; if (!ring || ring->type != K_KEYRING) continue;
            for (unsigned j = 0; j < ring->link_count; j++) if (ring->links[j] == serial) { unlink_member(ring, j); break; }
        }
        return 0;
    }
    case 22: {   /* GET_PERSISTENT: the user keyring stands in for the persistent one */
        k = special(-4, true); if (!k) return -126;
        if ((int32_t)r->rdx) {
            struct key* dest = lookup((int32_t)r->rdx, L_CREATE, KP_WRITE, &e, NULL); if (!dest) return e;
            if ((e = link_key(dest, k, false))) return e;
        }
        return k->serial;
    }
    case 29: {   /* RESTRICT_KEYRING: NULL type and restriction = reject every new link */
        if (!(k = lookup(id, 0, KP_SETATTR, &e, NULL))) return e;
        char type_text[32] = "";
        if (r->rdx) {
            if (!r->r10) return -22;
            int error = copy_type(r->rdx, type_text); if (error) return error;
            if ((error = check_string(r->r10, 4096))) return error;
        } else if (r->r10) return -22;
        if (k->type != K_KEYRING) return -20;
        if (r->rdx) return type_of(type_text) ? -2 : -126;   /* known types offer no restriction scheme; unknown: ENOKEY */
        if (k->restricted) return -17;
        k->restricted = true; return 0;
    }
    case 30: {   /* MOVE key from one keyring to another (KEYCTL_MOVE_EXCL = 1) */
        if (r->r8 & ~1ULL) return -22;
        if (!(k = lookup(id, L_CREATE, KP_LINK, &e, NULL))) return e;
        struct key* from = lookup((int32_t)r->rdx, 0, KP_WRITE, &e, NULL); if (!from) return e;
        struct key* to = lookup((int32_t)r->r10, L_CREATE, KP_WRITE, &e, NULL); if (!to) return e;
        if (from->type != K_KEYRING || to->type != K_KEYRING) return -20;
        if (from == to) return 0;
        unsigned index = 0; while (index < from->link_count && from->links[index] != k->serial) index++;
        if (index == from->link_count) return -2;
        k->referenced++; from->referenced++;   /* pinned: a displacement below may drop either */
        int error = link_key(to, k, (r->r8 & 1) != 0);
        if (!error) {
            for (index = 0; index < from->link_count; index++)
                if (from->links[index] == k->serial) { from->links[index] = from->links[--from->link_count]; k->referenced--; break; }
        }
        drop(from); drop(k);
        return error;
    }
    case 31: {   /* CAPABILITIES (buffer, buflen): capabilities, persistent keyrings, invalidate, restrict_keyring, move */
        uint8_t caps[2] = { 0x01 | 0x02 | 0x20 | 0x40 | 0x80, 0 };
        uint64_t n = r->rdx < 2 ? r->rdx : 2;
        if (r->rsi && n && copy_to_user((void*)r->rsi, caps, n)) return -14;
        return 2;
    }
    }
    return -95;
}
/* A process has ended or made a session of its own (process.c): the keyring of a session goes with its last process. */
void keyring_session_left(uint32_t session) {
    bool serves = false;
    for (unsigned i = 0; i < MAX_KEYS && !serves; i++)
        serves = keys[i] && keys[i]->owner_kind == OWNER_SESSION && (keys[i]->owner_id == session || (session && keys[i]->alias_session == session));
    if (serves && !task_session_alive(session)) session_release(session, NULL);
}
/* process.c terminate (the last thread): the process's thread and process keyrings go with it (Linux exit_creds), its
 * request-key default too; a session keyring goes once no live process of its session is left, the user and
 * user-session keyrings once no live task runs as their UID (Linux frees them with the user_struct). */
void keyring_process_exec(uint32_t pid) {   /* process.c task_exec: a new program starts without them (Linux prepare_exec_creds) */
    for (unsigned i = 0; i < MAX_KEYS; i++) {
        struct key* k = keys[i];
        if (!k || (k->owner_kind != OWNER_PROCESS && k->owner_kind != OWNER_THREAD) || k->owner_id != pid) continue;
        k->owner_kind = 0; k->referenced++; drop(k);
    }
}
void keyring_process_exit(uint32_t pid, uint32_t session) {
    keyring_process_exec(pid);
    for (unsigned i = 0; i < REQKEY_SLOTS; i++) if (reqkey_choices[i].value && reqkey_choices[i].pid == pid) reqkey_choices[i].value = 0;
    reqkey_shrink(); keyring_session_left(session);
    for (unsigned i = 0; i < MAX_KEYS; i++) {
        struct key* k = keys[i];
        if (!k || (k->owner_kind != OWNER_USER && k->owner_kind != OWNER_USER_SESSION) || task_uid_alive((uint32_t)k->owner_id)) continue;
        k->owner_kind = 0; k->referenced++; drop(k);
    }
}
int64_t keyring_call(struct registers* r) {
    switch (r->rax) {
    case 248: return add_key(r);
    case 249: return request_key(r);
    case 250: return keyctl(r);
    }
    return -38;
}
