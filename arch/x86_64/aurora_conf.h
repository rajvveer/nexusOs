/* Settings files that Aurora keeps where any program of a user can put something else: ~/.aurora, ~/.config, /run/user/UID.
 * Aurora has one thread and is pid 1: opening a FIFO waits for its other side and holds up the whole system, a huge or
 * growing file fills the memory, a link leads into another file. So what is read is a copy of a regular file of a sensible
 * size that belongs to this user, to root or to the first account (whose folder has the settings of the whole desktop), and
 * a file is written as a new one, in a folder that is no link and belongs to this user or to root, and takes the place of
 * the old one when it is complete. In another user's home Aurora reads and writes nothing (aurora_session_foreign()). */
#ifndef AURORA_CONF_H
#define AURORA_CONF_H
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define AURORA_CONF_MAX (1 << 20)
#define AURORA_CONF_FIRST_UID 1000
/* As fopen(path, "re"); NULL: errno. flags: O_NOFOLLOW, or 0 for a file that is not Aurora's own and may be a link. */
static inline FILE* aurora_conf_open(const char* path, int flags) {
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC | flags), error = 0; if (fd < 0) return NULL;
    struct stat st; uid_t me = getuid(); FILE* copy = NULL; char* text = NULL; size_t size = 0;
    if (fstat(fd, &st)) error = errno;
    else if (!S_ISREG(st.st_mode)) error = EINVAL;
    else if (me && st.st_uid && st.st_uid != me && st.st_uid != AURORA_CONF_FIRST_UID) error = EPERM;
    else if (st.st_size > AURORA_CONF_MAX) error = EFBIG;
    else if (!(text = malloc((size_t)st.st_size + 1)) || !(copy = fmemopen(NULL, (size_t)st.st_size + 1, "w+"))) error = ENOMEM;
    while (!error && size < (size_t)st.st_size) {
        ssize_t n = read(fd, text + size, (size_t)st.st_size - size);
        if (n > 0) size += (size_t)n; else if (!n) break; else if (errno != EINTR) error = errno;
    }
    if (!error && (fwrite(text, 1, size, copy) != size || fflush(copy))) error = EIO;
    if (!error) rewind(copy); else if (copy) { fclose(copy); copy = NULL; }
    free(text); close(fd); if (error) errno = error;
    return copy;
}
static inline FILE* aurora_conf_read(const char* path) { return aurora_conf_open(path, O_NOFOLLOW); }
/* Puts text in place of the file at path; its folder is made when it is missing. false: errno, the old file is as it was.
 * flush: on the disk first, so that a power cut leaves the old file or the new one. */
static inline bool aurora_conf_save(const char* path, const char* text, size_t size, bool flush) {
    char folder[PATH_MAX], fresh[NAME_MAX + 1]; const char* slash = strrchr(path, '/'); struct stat st; int fd = -1, error = 0;
    if (!slash || slash == path || (size_t)(slash - path) >= sizeof(folder) || (size_t)snprintf(fresh, sizeof(fresh), "%s.new", slash + 1) >= sizeof(fresh)) { errno = EINVAL; return false; }
    memcpy(folder, path, (size_t)(slash - path)); folder[slash - path] = 0; mkdir(folder, 0755);
    int dir = open(folder, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); if (dir < 0) return false;
    if (fstat(dir, &st)) error = errno;
    else if (getuid() && st.st_uid && st.st_uid != getuid()) error = EPERM;
    else { unlinkat(dir, fresh, 0); fd = openat(dir, fresh, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644); if (fd < 0) error = errno; }
    for (size_t at = 0; !error && at < size;) {
        ssize_t n = write(fd, text + at, size - at);
        if (n > 0) at += (size_t)n; else if (!n) error = EIO; else if (errno != EINTR) error = errno;
    }
    if (fd >= 0) {
        if (!error && flush && fsync(fd)) error = errno;
        if (close(fd) && !error) error = errno;
        if (!error && renameat(dir, fresh, dir, slash + 1)) error = errno;
        if (error) unlinkat(dir, fresh, 0);
    }
    close(dir); if (error) errno = error;
    return !error;
}
#endif
