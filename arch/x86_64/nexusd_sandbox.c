/* nexusd: the sandbox of a system service (included by nexusd.c; shares its state).
 *
 *   PrivateTmp=yes                 /tmp and /var/tmp of its own: empty when the unit starts, deleted when it ended
 *   ProtectSystem=yes              /usr /boot /efi (and /bin /sbin /lib* where they are no links) are read-only; full: /etc
 *                                  too; strict: every folder of / but /dev /proc /sys, /home /root /run/user
 *   ProtectHome=yes                /home /root /run/user are closed; read-only; tmpfs: empty
 *   ReadOnlyPaths= ReadWritePaths= InaccessiblePaths=   the same by path; "-PATH": only when it exists; "/": every folder of
 *                                  it but /dev /proc /sys
 *   CapabilityBoundingSet=         the only capabilities the service and its programs can have; "~...": all but these
 *   NoNewPrivileges=               (spawn() in nexusd.c)
 *
 * As systemd does it: the child gets a mount namespace of its own between fork and exec. First every place becomes a mount
 * (itself bound to itself, or a closed, empty or private folder below BOX_DIR), then the flags are set. Of nested places the
 * innermost decides, at the same place the stricter one; below a closed or private one nothing else counts.
 * RuntimeDirectory= StateDirectory= LogsDirectory= CacheDirectory= stay writable. A command with the prefix "+" runs outside.
 * A sandbox that cannot be made ends the start (exit status 226, capabilities 218). Settings that nexusd does not know, or
 * cannot apply because it is not root, are named in the journal when the unit starts first. */
#define BOX_DIR NEXUSD_RUN "/private"   /* root's (0700): none, file (nobody's), empty, UNIT/tmp, UNIT/var-tmp, .gone-N (being deleted) */

static bool falsy(const char* v) { return !*v || !strcmp(v, "no") || !strcmp(v, "false") || !strcmp(v, "0") || !strcmp(v, "off"); }
/* A setting that nexusd does not apply; switched off (again) it is none. */
static void box_ignored(struct unit* u, const char* key, const char* value) {
    struct strlist* l = &u->box.ignored;
    if (!falsy(value)) { if (!sl_has(l, key)) sl_add(l, key); return; }
    for (unsigned i = 0; i < l->n; i++) if (!strcmp(l->v[i], key)) { free(l->v[i]); l->v[i] = l->v[--l->n]; l->v[l->n] = NULL; return; }
}
static uint64_t capability(const char* name) {
    static const char* const names[] = {"chown", "dac_override", "dac_read_search", "fowner", "fsetid", "kill", "setgid", "setuid", "setpcap", "linux_immutable",
        "net_bind_service", "net_broadcast", "net_admin", "net_raw", "ipc_lock", "ipc_owner", "sys_module", "sys_rawio", "sys_chroot", "sys_ptrace", "sys_pacct",
        "sys_admin", "sys_boot", "sys_nice", "sys_resource", "sys_time", "sys_tty_config", "mknod", "lease", "audit_write", "audit_control", "setfcap",
        "mac_override", "mac_admin", "syslog", "wake_alarm", "block_suspend", "audit_read", "perfmon", "bpf", "checkpoint_restore"};
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); i++) if (!strncasecmp(name, "CAP_", 4) && !strcasecmp(name + 4, names[i])) return 1ULL << i;
    return 0;
}
static bool box_set_key(struct unit* u, const char* key, const char* value) {   /* false: not one of these, or a value it does not have */
    struct sandbox* b = &u->box; bool yes = truthy(value), known = true;
    struct strlist* l = !strcmp(key, "ReadOnlyPaths") || !strcmp(key, "ReadOnlyDirectories") ? &b->ro : !strcmp(key, "ReadWritePaths") || !strcmp(key, "ReadWriteDirectories") ? &b->rw :
                        !strcmp(key, "InaccessiblePaths") || !strcmp(key, "InaccessibleDirectories") ? &b->closed : NULL;
    bool caps = !strcmp(key, "CapabilityBoundingSet"), tmp = !strcmp(key, "PrivateTmp"), sys = !strcmp(key, "ProtectSystem"), home = !strcmp(key, "ProtectHome");
    if (!l && !caps && !tmp && !sys && !home) return false;
    if (!root_mode) { box_ignored(u, key, value); return true; }
    if (tmp) { b->tmp = yes || !strcmp(value, "disconnected"); known = b->tmp; }
    if (sys) { b->system = yes ? 1 : !strcmp(value, "full") ? 2 : !strcmp(value, "strict") ? 3 : 0; known = b->system; }
    if (home) { b->home = yes ? 1 : !strcmp(value, "read-only") ? 2 : !strcmp(value, "tmpfs") ? 3 : 0; known = b->home; }
    if (tmp || sys || home) return known || falsy(value);
    bool invert = caps && *value == '~'; struct strlist words = {0}; sl_words(&words, value + invert);
    if (caps) {   /* a further line adds to the list or, with "~", takes away from it; "" is none, "~" all */
        uint64_t sum = 0;
        for (unsigned i = 0; i < words.n; i++) { uint64_t bit = capability(words.v[i]); if (!bit) mlog(4, "%s: unknown capability %s ignored", u->name, words.v[i]); sum |= bit; }
        if (!sum || b->caps == ~0ULL) b->caps = invert ? ~sum : sum; else if (invert) b->caps &= ~sum; else b->caps |= sum;
    } else if (!words.n) sl_clear(l);
    else for (unsigned i = 0; i < words.n; i++) {
        const char* p = words.v[i] + strspn(words.v[i], "-+");
        if (*p != '/') mlog(4, "%s: %s: %s is not an absolute path, ignored", u->name, key, words.v[i]); else sl_add(l, words.v[i]);
    }
    sl_clear(&words); return true;
}
static void box_free(struct sandbox* b) { sl_clear(&b->ro); sl_clear(&b->rw); sl_clear(&b->closed); sl_clear(&b->ignored); }
static bool box_needed(const struct sandbox* b) { return b->tmp || b->system || b->home || b->ro.n || b->closed.n; }
static void box_report(struct unit* u) {   /* once after the unit was loaded */
    struct sandbox* b = &u->box; if (b->told) return;
    char list[900] = ""; size_t n = 0; b->told = true;
    for (unsigned i = 0; i < b->ignored.n && n < sizeof(list); i++) n += (size_t)snprintf(list + n, sizeof(list) - n, " %s", b->ignored.v[i]);
    if (n) mlog(5, "%s: settings that are not applied%s:%s", u->name, root_mode ? "" : " (nexusd is not root here)", list);
}

/* ---- the folders below BOX_DIR ---- */
static unsigned box_gone;
static bool box_aside(int from, const char* name, int to) {   /* from/name gets a name that box_sweep(to) deletes */
    char gone[32]; int r;
    do snprintf(gone, sizeof(gone), ".gone-%u", ++box_gone); while ((r = renameat(from, name, to, gone)) && (errno == ENOTEMPTY || errno == EEXIST));
    return !r;
}
/* Deletes every .gone-N in the folder `at`. A folder inside one moves up beside it first: links are not followed and no
 * depth is too deep, whoever made what is in there, and also while its programs still run. */
static void box_sweep(int at) {
    for (bool more = true; more;) {
        int again = openat(at, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC); DIR* d = again >= 0 ? fdopendir(again) : NULL; struct dirent *e, *f;
        if (!d) { if (again >= 0) close(again); return; }
        more = false;
        while ((e = readdir(d))) {
            if (strncmp(e->d_name, ".gone-", 6)) continue;
            int in = openat(at, e->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); DIR* s = in >= 0 ? fdopendir(in) : NULL;
            while (s && (f = readdir(s))) {
                if (!strcmp(f->d_name, ".") || !strcmp(f->d_name, "..") || !unlinkat(in, f->d_name, 0) || !unlinkat(in, f->d_name, AT_REMOVEDIR)) continue;
                if ((errno == ENOTEMPTY || errno == EEXIST) && box_aside(in, f->d_name, at)) more = true;
            }
            if (s) closedir(s); else if (in >= 0) close(in);
            if (unlinkat(at, e->d_name, AT_REMOVEDIR) && errno == ENOTDIR) unlinkat(at, e->d_name, 0);
        }
        closedir(d);
    }
}
/* The same in a process of its own: a service can leave a lot. It holds nothing of the manager's (the lock!). */
static void box_sweeper(int at) {
    pid_t pid = fork(); if (pid) return;   /* (no process: what is left goes at the next start of the manager) */
    signal(SIGTERM, SIG_DFL); signal(SIGINT, SIG_DFL); signal(SIGHUP, SIG_DFL);
    if (dup2(at, 0) < 0 || syscall(436, 3, ~0U, 0)) _exit(1);   /* close_range */
    box_sweep(0); _exit(0);
}
static bool box_folder(const char* path, mode_t mode) { return (!mkdir(path, 0700) || errno == EEXIST) && !chmod(path, mode); }
/* What the unit's places are bound to: made before each of its commands, there until box_leave(). */
static bool box_prepare(struct unit* u) {
    if (!box_needed(&u->box)) return true;
    char p[PATH_MAX]; int file = -1;
    if (!box_folder(BOX_DIR, 0700) || !box_folder(BOX_DIR "/none", 0) || !box_folder(BOX_DIR "/empty", 0755) ||
        (file = open(BOX_DIR "/file", O_RDONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0)) < 0) return false;
    close(file); if (!u->box.tmp) return true;
    snprintf(p, sizeof(p), BOX_DIR "/%s", u->name); if (!box_folder(p, 0700)) return false;
    u->box.folders = true;
    snprintf(p, sizeof(p), BOX_DIR "/%s/tmp", u->name); if (!box_folder(p, 01777)) return false;
    snprintf(p, sizeof(p), BOX_DIR "/%s/var-tmp", u->name); return box_folder(p, 01777);
}
static void box_leave(struct unit* u) {   /* the unit ended */
    if (!u->box.folders || shutting_down) return;   /* (clean_folder() at the next start) */
    u->box.folders = false; int at = open(BOX_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC); if (at < 0) return;
    if (box_aside(at, u->name, at)) box_sweeper(at);
    close(at);
}
/* Empties a folder at the manager's start; services of an earlier one may still run and own folders in there. */
static void clean_folder(const char* dir, bool run) {
    int at = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); DIR* d = at >= 0 ? fdopendir(at) : NULL; struct dirent* e;
    if (!d) { if (at >= 0) close(at); return; }
    bool left = false;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        /* Aurora starts nexus-netd before nexusd. Its socket and the supplicant's control directory survive manager restarts. */
        if (run && (!strcmp(e->d_name, "user") || !strcmp(e->d_name, "nexus") ||
                    !strcmp(e->d_name, "nexus-netd.sock") || !strcmp(e->d_name, "nexus-wpa"))) continue;
        if (!strncmp(e->d_name, ".gone-", 6)) left = true;
        else if (unlinkat(at, e->d_name, 0) && unlinkat(at, e->d_name, AT_REMOVEDIR)) left |= box_aside(at, e->d_name, at);
    }
    if (left) box_sweeper(at);
    closedir(d);
}

/* ---- in the child ---- */
enum box_mode { BOX_CLOSED, BOX_EMPTY, BOX_PRIVATE, BOX_RO, BOX_RW };   /* the stricter one first */
struct box_place { char* path; const char* source; enum box_mode mode; bool done; };
static struct box_place places[512]; static unsigned nplaces;
static void box_fail(const char* what, const char* path) { fprintf(stderr, "nexusd: the sandbox cannot be made: %s %s: %s\n", what, path, strerror(errno)); _exit(226); }
static void box_add(const char* path, enum box_mode mode, const char* source, bool optional) {
    char* real = realpath(path, NULL);
    if (!real && optional && (errno == ENOENT || errno == ENOTDIR)) return;
    if (real && nplaces == sizeof(places) / sizeof(*places)) { errno = ENOSPC; free(real); real = NULL; }
    if (!real) box_fail("place", path);
    places[nplaces++] = (struct box_place){real, source, mode, false};
}
static void box_add_root(enum box_mode mode, bool homes) {   /* every folder of / (a mount on / itself would not be seen: the root stays the one below it) */
    static const char* const not[] = {".", "..", "dev", "proc", "sys", "home", "root"};
    DIR* d = opendir("/"); struct dirent* e; struct stat st; if (!d) box_fail("folder", "/");
    while ((e = readdir(d))) {
        bool skip = false; for (unsigned i = 0; i < (homes ? 5 : 7); i++) if (!strcmp(e->d_name, not[i])) skip = true;
        char p[300]; snprintf(p, sizeof(p), "/%s", e->d_name);
        if (!skip && !lstat(p, &st) && S_ISDIR(st.st_mode)) box_add(p, mode, NULL, true);
    }
    closedir(d);
}
static void box_add_list(const struct strlist* l, enum box_mode mode) {
    for (unsigned i = 0; i < l->n; i++) {
        const char* p = l->v[i] + strspn(l->v[i], "-+");
        if (p[strspn(p, "/")]) box_add(p, mode, NULL, memchr(l->v[i], '-', (size_t)(p - l->v[i])) != NULL); else if (mode != BOX_RW) box_add_root(mode, true);
    }
}
static int box_compare(const void* a, const void* b) {   /* a folder before what is in it */
    const struct box_place *x = a, *y = b; int r = strcmp(x->path, y->path); return r ? r : (int)x->mode - (int)y->mode;
}
static struct box_place* box_around(const char* path) {   /* the innermost place that path is or is in */
    struct box_place* best = NULL; size_t most = 0;
    for (unsigned i = 0; i < nplaces; i++) {
        size_t n = strlen(places[i].path);
        if (n > most && !strncmp(path, places[i].path, n) && (!path[n] || path[n] == '/')) { best = &places[i]; most = n; }
    }
    return best;
}
static void box_flags(void) {   /* the read-only places and the mounts in them; what else a mount forbids stays */
    static const struct { const char* name; unsigned long flag; } known[] = {{"nosuid", MS_NOSUID}, {"nodev", MS_NODEV}, {"noexec", MS_NOEXEC},
        {"noatime", MS_NOATIME}, {"nodiratime", MS_NODIRATIME}, {"relatime", MS_RELATIME}, {"nosymfollow", 256}};
    FILE* f = fopen("/proc/self/mountinfo", "re"); char* line = NULL; size_t size = 0; if (!f) box_fail("file", "/proc/self/mountinfo");
    while (getline(&line, &size, f) > 0) {   /* "36 35 98:0 /root /place rw,noatime ... - type source options", blanks as \040 */
        char *save = NULL, *word = strtok_r(line, " \n", &save); for (int i = 0; word && i < 4; i++) word = strtok_r(NULL, " \n", &save);
        char* options = word ? strtok_r(NULL, " \n", &save) : NULL; if (!options) continue;
        char *path = word, *out = word;
        for (; *word; word++) {
            if (*word == '\\' && word[1] >= '0' && word[1] <= '3' && word[2] >= '0' && word[2] <= '7' && word[3] >= '0' && word[3] <= '7') {
                *out++ = (char)((word[1] - '0') << 6 | (word[2] - '0') << 3 | (word[3] - '0')); word += 3; } else *out++ = *word;
        }
        *out = 0;
        struct box_place* p = box_around(path); bool own = p && !strcmp(p->path, path);
        if (!p || p->mode == BOX_RW || p->mode == BOX_PRIVATE || (p->mode != BOX_RO && !own)) continue;
        unsigned long flags = 0;
        for (char* o = strtok_r(options, ",", &save); o; o = strtok_r(NULL, ",", &save)) for (unsigned i = 0; i < sizeof(known) / sizeof(*known); i++) if (!strcmp(o, known[i].name)) flags |= known[i].flag;
        if (!mount(NULL, path, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY | flags, NULL)) { if (own) p->done = true; }
        else if (own || (errno != EINVAL && errno != ENOENT)) box_fail("read-only", path);   /* (another mount is gone meanwhile, or lies under one of these) */
    }
    free(line); fclose(f);
    for (unsigned i = 0; i < nplaces; i++) if (places[i].mode != BOX_RW && places[i].mode != BOX_PRIVATE && !places[i].done) { errno = ENOENT; box_fail("mount", places[i].path); }
}
static void box_mounts(const struct unit* u) {
    static char tmp[2][PATH_MAX]; const struct sandbox* b = &u->box; unsigned n = 0;
    static const char* const system[] = {"/usr", "/boot", "/efi", "/bin", "/sbin", "/lib", "/lib32", "/lib64", "/libx32", "/etc"}, * const homes[] = {"/home", "/root", "/run/user"};
    if (unshare(CLONE_NEWNS)) box_fail("namespace of", u->name);
    if (mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL)) box_fail("mount", "/");   /* nothing done here is seen outside; a drive that is unmounted there goes here too */
    if (b->system == 3) { box_add_root(BOX_RO, false); box_add("/run/user", BOX_RW, NULL, true); }
    else for (unsigned i = 0; b->system && i < (b->system == 2 ? 10 : 9); i++) box_add(system[i], BOX_RO, NULL, true);
    for (unsigned i = 0; b->home && i < 3; i++) box_add(homes[i], b->home == 1 ? BOX_CLOSED : b->home == 2 ? BOX_RO : BOX_EMPTY, NULL, true);
    for (unsigned i = 0; b->tmp && i < 2; i++) { snprintf(tmp[i], sizeof(tmp[i]), BOX_DIR "/%s/%s", u->name, i ? "var-tmp" : "tmp"); box_add(i ? "/var/tmp" : "/tmp", BOX_PRIVATE, tmp[i], true); }
    box_add_list(&b->closed, BOX_CLOSED); box_add_list(&b->ro, BOX_RO); box_add_list(&b->rw, BOX_RW);
    const struct { const struct strlist* l; const char* base; } own[] = {{&u->runtime_dirs, "/run"}, {&u->state_dirs, "/var/lib"}, {&u->logs_dirs, "/var/log"}, {&u->cache_dirs, "/var/cache"}};
    for (unsigned s = 0; s < 4; s++) for (unsigned i = 0; i < own[s].l->n; i++) {
        char p[PATH_MAX]; snprintf(p, sizeof(p), "%s/%s", own[s].base, own[s].l->v[i]); if (own[s].l->v[i][0] != '/' && !strstr(own[s].l->v[i], "..")) box_add(p, BOX_RW, NULL, true); }
    qsort(places, nplaces, sizeof(*places), box_compare);
    unsigned all = nplaces; nplaces = 0;
    for (unsigned i = 0; i < all; i++) {   /* only what changes something: not twice the same, nothing in a closed or private place */
        struct box_place p = places[i], *around = box_around(p.path); bool same = around && !strcmp(around->path, p.path);
        if (same || (around && around->mode < BOX_RO) || (around ? around->mode : BOX_RW) == p.mode) continue;
        places[nplaces++] = p;
    }
    for (int last = 0; last < 2; last++) for (unsigned i = 0; i < nplaces; i++) {   /* the folders that BOX_DIR is in come last: what is bound from there must be in sight */
        struct box_place* p = &places[i]; struct stat st; n = (unsigned)strlen(p->path);
        if ((!strncmp(BOX_DIR, p->path, n) && BOX_DIR[n] == '/') != last) continue;
        if (stat(p->path, &st)) box_fail("place", p->path);
        const char* from = p->mode == BOX_CLOSED ? S_ISDIR(st.st_mode) ? BOX_DIR "/none" : BOX_DIR "/file" : p->mode == BOX_EMPTY ? BOX_DIR "/empty" : p->mode == BOX_PRIVATE ? p->source : p->path;
        if (mount(from, p->path, NULL, MS_BIND | (from == p->path ? MS_REC : 0), NULL)) box_fail("mount", p->path);
    }
    box_flags();
}
static void box_enter(const struct unit* u) {   /* as root, before the user changes */
    if (box_needed(&u->box)) box_mounts(u);
    for (int c = 0, have; u->box.caps != ~0ULL && c < 64 && (have = prctl(PR_CAPBSET_READ, c, 0, 0, 0)) >= 0; c++)
        if (have && !(u->box.caps >> c & 1) && prctl(PR_CAPBSET_DROP, c, 0, 0, 0)) { fprintf(stderr, "nexusd: CapabilityBoundingSet: %s\n", strerror(errno)); _exit(218); }
}
