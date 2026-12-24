/* Devices v1 hierarchy. Included by process.c under the big kernel lock.
 * Each thread owns a slot, inherited on clone. An open file uses a generation
 * as well as a slot so it cannot modify a new group after rmdir. */
#define CG_SLOTS 64
#define CG_RULES 64
#define CG_STAR (~0U)
enum { CG_DIR, CG_PROCS, CG_TASKS, CG_ALLOW, CG_DENY, CG_LIST, CG_FILES };
static const char* const cg_names[] = {"", "cgroup.procs", "tasks", "devices.allow", "devices.deny", "devices.list"};
struct cg_rule { unsigned major, minor; char type; unsigned char access; };
struct cg_group {
    char path[224];
    unsigned generation, parent, count;
    bool whitelist;
    struct cg_rule rules[CG_RULES];
};
static struct cg_group cg[CG_SLOTS];

static bool cg_live(unsigned i) { return !i || cg[i].path[0]; }
static unsigned cg_node(unsigned i, unsigned file) {
    return CG_BASE + (cg[i].generation << 9) + i * 8 + file;
}
static int cg_index(unsigned node) {
    unsigned i = (node >> 3) & 63;
    return cg_live(i) && cg_node(i, node & 7) == node && (node & 7) < CG_FILES ? (int)i : -2;
}
unsigned cg_total(void) {
    unsigned n = 1;
    for (unsigned i = 1; i < CG_SLOTS; i++) if (cg_live(i)) n++;
    return n;
}
const char* cg_task_path(uint32_t tid) {
    struct task* t = find(tid);
    return t && t->devices_group ? cg[t->devices_group].path : "/";
}
/* The host sets the rules: a container's root (in a PID namespace of its own) may be the host's uid 0, and could lift them. */
static bool cg_admin(void) { return credentials_capable(credentials_current(), NULL, 21) && task_pid_namespace() == pid_namespace_root(); }
static const char* cg_leaf(const char* path) {
    const char* last = path;
    while (*path) if (*path++ == '/') last = path;
    return last;
}
int cg_resolve(const char* full, unsigned* node) {
    const char* path = full + sizeof(CG_ROOT) - 1;
    const char* leaf = cg_leaf(path);
    for (unsigned i = 0; i < CG_SLOTS; i++) {
        if (!cg_live(i)) continue;
        if (!strcmp(path, cg[i].path)) { *node = cg_node(i, 0); return 0; }
        unsigned n = strlen(cg[i].path);
        if (leaf != path && (unsigned)(leaf - path) == n + 1 && !strncmp(path, cg[i].path, n))
            for (unsigned f = 1; f < CG_FILES; f++)
                if (!strcmp(leaf, cg_names[f])) { *node = cg_node(i, f); return 0; }
    }
    return -2;
}
int cg_change(const char* full, bool create) {
    if (!cg_admin()) return -1;
    const char* path = full + sizeof(CG_ROOT) - 1;
    if (!*path) return create ? -17 : -16;
    if (strlen(path) >= sizeof(cg[0].path)) return -36;
    unsigned node;
    if (!cg_resolve(full, &node)) {
        if (create) return -17;
        if (node & 7) return -20;
        unsigned i = cg_index(node);
        for (struct task* t = tasks; t; t = t->next)
            if (t->state != ZOMBIE && t->devices_group == i) return -16;
        for (unsigned j = 1; j < CG_SLOTS; j++) if (cg_live(j) && cg[j].parent == i) return -16;
        cg[i].path[0] = 0;
        return 0;
    }
    if (!create) return -2;
    const char* leaf = cg_leaf(path);
    if (!*leaf || !strcmp(leaf, ".") || !strcmp(leaf, "..")) return -22;
    for (const char* p = leaf; *p; p++) if ((unsigned char)*p < 32) return -22;
    unsigned len = (unsigned)(leaf - path) - 1;
    for (unsigned parent = 0; parent < CG_SLOTS; parent++) {
        if (!cg_live(parent) || strlen(cg[parent].path) != len || strncmp(cg[parent].path, path, len)) continue;
        for (unsigned i = 1; i < CG_SLOTS; i++) if (!cg_live(i) && cg[i].generation < 0xfffff) {
            unsigned generation = cg[i].generation + 1;
            cg[i] = cg[parent];
            cg[i].generation = generation;
            cg[i].parent = parent;
            strcpy(cg[i].path, path);
            return 0;
        }
        return -28;
    }
    return -2;
}
int cg_path(unsigned node, char* out, unsigned capacity) {
    int i = cg_index(node);
    if (i < 0) return i;
    unsigned file = node & 7;
    unsigned size = sizeof(CG_ROOT) - 1 + strlen(cg[i].path) + (file ? 1 + strlen(cg_names[file]) : 0);
    if (size >= capacity) return -36;
    strcpy(out, CG_ROOT); strcat(out, cg[i].path);
    if (file) { strcat(out, "/"); strcat(out, cg_names[file]); }
    return (int)size;
}
int cg_stat(unsigned node, struct linux_stat* st) {
    if (cg_index(node) < 0) return -2;
    unsigned file = node & 7;
    memset(st, 0, sizeof(*st));
    st->dev = 15; st->ino = node; st->block_size = 4096; st->nlink = file ? 1 : 2;
    st->mode = !file ? 0040755 : file == CG_LIST ? 0100444 : file >= CG_ALLOW ? 0100200 : 0100644;
    st->uid = credentials_visible_id(0, false); st->gid = credentials_visible_id(0, true);
    return 0;
}
int cg_entry(unsigned node, uint64_t pos, struct directory_item* out) {
    int i = cg_index(node);
    if (i < 0 || (node & 7)) return -20;
    memset(out, 0, sizeof(*out)); out->next = pos + 1; out->type = 4;
    if (pos < 2) { strcpy(out->name, pos ? ".." : "."); out->inode = pos ? cg_node(cg[i].parent, 0) : node; return 1; }
    if (pos <= CG_FILES) {
        strcpy(out->name, cg_names[pos - 1]); out->inode = node + pos - 1; out->type = 8; return 1;
    }
    pos -= CG_FILES + 1;
    for (unsigned j = 1; j < CG_SLOTS; j++)
        if (cg_live(j) && cg[j].parent == (unsigned)i && !pos--) {
            strcpy(out->name, cg_leaf(cg[j].path)); out->inode = cg_node(j, 0); return 1;
        }
    return 0;
}
static bool cg_covers(struct cg_rule a, struct cg_rule b) {
    return a.type == b.type && (a.major == CG_STAR || a.major == b.major) && (a.minor == CG_STAR || a.minor == b.minor);
}
static bool cg_intersects(struct cg_rule a, struct cg_rule b) {
    return a.type == b.type && (a.major == CG_STAR || b.major == CG_STAR || a.major == b.major)
        && (a.minor == CG_STAR || b.minor == CG_STAR || a.minor == b.minor);
}
static bool cg_permits(unsigned i, struct cg_rule r) {
    for (;;) {
        struct cg_group* g = &cg[i];
        unsigned mask = 0;
        for (unsigned j = 0; j < g->count; j++) {
            struct cg_rule a = g->rules[j];
            if (g->whitelist ? cg_covers(a, r) : cg_intersects(a, r)) mask |= a.access;
        }
        if (g->whitelist ? (mask & r.access) != r.access : (mask & r.access) != 0) return false;
        if (!i) return true;
        i = g->parent;
    }
}
bool cg_device(unsigned mode, uint32_t dev, unsigned access) {
    unsigned type = mode & 0170000;
    if (!current || (type != 0020000 && type != 0060000)) return true;
    struct cg_rule r = {(dev >> 8) & 4095, (dev & 255) | ((dev >> 12) & 0xfff00), type == 0020000 ? 'c' : 'b', access};
    return cg_permits(current->devices_group, r);
}
bool cg_confined(void) { return current && current->devices_group; }   /* in a group with rules of its own: Android's container */
static void cg_space(char** p) { while (**p == ' ' || **p == '\t' || **p == '\n') ++*p; }
static bool cg_uint(char** p, unsigned* value, unsigned limit) {
    *value = 0;
    if (**p < '0' || **p > '9') return false;
    while (**p >= '0' && **p <= '9') {
        unsigned digit = *(*p)++ - '0';
        if (*value > (limit - digit) / 10) return false;
        *value = *value * 10 + digit;
    }
    return true;
}
static bool cg_component(char** p, unsigned* value, unsigned limit) {
    if (**p == '*') { ++*p; *value = CG_STAR; return true; }
    return cg_uint(p, value, limit);
}
static int cg_update(unsigned i, bool allow, char* p) {
    struct cg_group* g = &cg[i];
    struct cg_rule r = {.type = *p};
    if (*p != 'a' && *p != 'c' && *p != 'b') return -22;
    p++;
    if (*p && *p != ' ' && *p != '\t' && *p != '\n') return -22;
    cg_space(&p);
    if (r.type == 'a') {
        if (*p && strcmp(p, "*:* rwm") && strcmp(p, "*:* rwm\n")) return -22;
        for (unsigned j = 1; j < CG_SLOTS; j++) if (cg_live(j) && cg[j].parent == i) return -16;
        if (allow && i && (cg[g->parent].whitelist || cg[g->parent].count)) return -1;
        g->whitelist = !allow; g->count = 0; return 0;
    }
    if (!cg_component(&p, &r.major, 4095) || *p++ != ':' || !cg_component(&p, &r.minor, 1048575)) return -22;
    if (*p != ' ' && *p != '\t') return -22;
    cg_space(&p);
    while (*p == 'r' || *p == 'w' || *p == 'm') {
        r.access |= *p == 'r' ? 1 : *p == 'w' ? 2 : 4; p++;
    }
    cg_space(&p);
    if (*p || !r.access) return -22;
    if (allow && i && !cg_permits(g->parent, r)) return -1;
    if (allow == g->whitelist) {
        for (unsigned j = 0; j < g->count; j++) {
            struct cg_rule* a = &g->rules[j];
            if (cg_covers(*a, r) && cg_covers(r, *a)) { a->access |= r.access; return 0; }
        }
        if (g->count == CG_RULES) return -28;
        g->rules[g->count++] = r; return 0;
    }
    /* Don't silently widen a wildcard exception when removing one device. */
    for (unsigned j = 0; j < g->count; j++)
        if ((r.access & g->rules[j].access) && cg_intersects(r, g->rules[j]) && !cg_covers(r, g->rules[j])) return -95;
    for (unsigned j = 0; j < g->count;) {
        struct cg_rule* a = &g->rules[j];
        if (cg_covers(r, *a)) a->access &= ~r.access;
        if (!a->access) *a = g->rules[--g->count]; else j++;
    }
    return 0;
}
bool cg_writable(unsigned node) {
    return cg_index(node) >= 0 && (node & 7) && (node & 7) < CG_LIST && cg_admin();
}
int64_t cg_write(unsigned node, uint64_t address, uint64_t count) {
    if (!cg_writable(node)) return -13;
    if (!count) return 0;
    char input[128];
    if (count >= sizeof(input)) return -22;
    if (!accessible(address, count, false) || copy_from_user(input, (void*)address, count)) return -14;
    input[count] = 0;
    if (strlen(input) != count) return -22;
    char* p = input; cg_space(&p);
    int i = cg_index(node);
    if (i < 0 || !cg_admin()) return -13;
    unsigned file = node & 7;
    if (file == CG_PROCS || file == CG_TASKS) {
        unsigned id;
        if (!cg_uint(&p, &id, 2147483647)) return -22;
        cg_space(&p); if (*p) return -22;
        struct task* target = id ? find(task_internal_pid(id)) : current;
        if (!target || target->state == ZOMBIE) return -3;
        if (file == CG_TASKS) target->devices_group = i;
        else for (struct task* t = tasks; t; t = t->next) if (t->process == target->process) t->devices_group = i;
    } else {
        int error = cg_update(i, file == CG_ALLOW, p);
        if (error) return error;
    }
    return (int64_t)count;
}
static void cg_format(char* out, unsigned n) {
    if (n == CG_STAR) strcpy(out, "*"); else uint_to_str(n, out);
}
int64_t cg_read(unsigned node, uint64_t address, uint64_t count, uint64_t offset) {
    int i = cg_index(node);
    if (i < 0) return -2;
    unsigned file = node & 7;
    if (file == CG_ALLOW || file == CG_DENY) return -13;
    if (!file) return -21;
    char out[4096]; unsigned used = 0;
    if (file == CG_LIST) {
        if (!cg[i].whitelist) { strcpy(out, "a *:* rwm\n"); used = strlen(out); }
        for (unsigned j = 0; cg[i].whitelist && j < cg[i].count; j++) {
            struct cg_rule a = cg[i].rules[j];
            char* p = out + used;
            *p++ = a.type; *p++ = ' '; cg_format(p, a.major); p += strlen(p);
            *p++ = ':'; cg_format(p, a.minor); p += strlen(p); *p++ = ' ';
            if (a.access & 1) *p++ = 'r';
            if (a.access & 2) *p++ = 'w';
            if (a.access & 4) *p++ = 'm';
            *p++ = '\n'; used = p - out;
        }
    } else {
        for (struct task* t = tasks; t; t = t->next) {
            if (t->state == ZOMBIE || t->devices_group != (unsigned)i) continue;
            if (file == CG_PROCS) {
                struct task* prior = tasks;
                while (prior != t && (prior->process != t->process || prior->state == ZOMBIE || prior->devices_group != (unsigned)i)) prior = prior->next;
                if (prior != t) continue;
            }
            unsigned id = task_visible_pid(file == CG_PROCS ? t->process->pid : t->pid);
            if (!id) continue;
            char line[16]; uint_to_str(id, line); strcat(line, "\n");
            unsigned n = strlen(line);
            if (offset >= n) { offset -= n; continue; }
            if (used + n > sizeof(out)) break;
            memcpy(out + used, line + offset, n - offset); used += n - offset; offset = 0;
        }
    }
    if (offset >= used) return 0;
    if (count > used - offset) count = used - offset;
    return copy_to_user((void*)address, out + offset, count) ? -14 : (int64_t)count;
}
