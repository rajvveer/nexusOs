/* Files that Aurora reads and writes in places where any program of a user can put something else (~/.aurora, ~/.config,
 * /run/user/UID). Opening a FIFO waits for its other side, a huge file fills the memory, a link leads into another file; and
 * Aurora has one thread and is pid 1, so what it waits for holds up the whole system. Only regular files of a sensible size
 * are read, and a file is always written as a new one. */
#ifndef AURORA_CONF_H
#define AURORA_CONF_H
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define AURORA_CONF_MAX (1 << 20)
static inline FILE* aurora_conf_read(const char* path) {   /* as fopen(path, "re"); EINVAL: something else than a settings file */
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY); if (fd < 0) return NULL;
    struct stat st; FILE* f = NULL;
    if (!fstat(fd, &st)) { if (S_ISREG(st.st_mode) && st.st_size <= AURORA_CONF_MAX) f = fdopen(fd, "r"); else errno = EINVAL; }
    if (!f) { int error = errno; close(fd); errno = error; }
    return f;
}
static inline FILE* aurora_conf_write(const char* path) {   /* as fopen(path, "we"), for the temporary name that is renamed afterwards */
    unlink(path); int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666); if (fd < 0) return NULL;
    FILE* f = fdopen(fd, "w"); if (!f) { int error = errno; close(fd); errno = error; }
    return f;
}
#endif
