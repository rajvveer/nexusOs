/* Desktop recovery is a preference for the next Aurora startup, never a login override. */
#ifndef AURORA_RECOVERY_H
#define AURORA_RECOVERY_H
#include "aurora_conf.h"

static inline bool recovery_path(char *path, size_t cap) {
    const char *home = getenv("HOME");
    if (!home || home[0] != '/') { errno = ENOENT; return false; }
    int n = snprintf(path, cap, "%s/.aurora/safe-next", home);
    if (n < 0 || (size_t)n >= cap) { errno = ENAMETOOLONG; return false; }
    return true;
}
static inline bool recovery_requested(void) {
    char path[PATH_MAX], line[12];
    if (!recovery_path(path, sizeof path)) return false;
    FILE *f = aurora_conf_read(path);
    if (!f) return false;
    bool on = fgets(line, sizeof line, f) && !strcmp(line, "once\n");
    fclose(f);
    return on;
}
static inline bool recovery_set(bool on) {
    char path[PATH_MAX];
    return recovery_path(path, sizeof path) &&
           aurora_conf_save(path, on ? "once\n" : "off\n", on ? 5 : 4, true);
}
#endif
