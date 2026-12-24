/* A text file as Notes keeps it: read whole, written beside the old one and renamed over it, and never saved over a
 * version that somebody else changed in the meantime. */
#ifndef AURORA_TEXTFILE_H
#define AURORA_TEXTFILE_H
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
struct text_file { char path[PATH_MAX]; struct stat seen; bool existed; };
/* The bytes (0-terminated, caller frees). NULL: errno, EILSEQ when it is binary; a missing file gives "" and existed false. */
static char* text_file_load(struct text_file* f, const char* path, size_t* size) {
    if (strlen(path) >= sizeof(f->path)) { errno = ENAMETOOLONG; return NULL; }
    memset(f, 0, sizeof(*f)); strcpy(f->path, path); *size = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK); if (fd < 0) return errno == ENOENT ? calloc(1, 1) : NULL;
    if (fstat(fd, &f->seen)) { int e = errno; close(fd); errno = e; return NULL; }
    if (!S_ISREG(f->seen.st_mode)) { close(fd); errno = EINVAL; return NULL; }
    if (f->seen.st_size > (64 << 20)) { close(fd); errno = EFBIG; return NULL; }
    size_t room = (size_t)f->seen.st_size + 4097, n = 0; char* text = malloc(room);
    while (text) {
        if (n + 4096 >= room) { char* p = realloc(text, room *= 2); if (!p) { free(text); text = NULL; break; } text = p; }
        ssize_t got = read(fd, text + n, room - n - 1); if (got < 0 && errno == EINTR) continue;
        if (got < 0) { int e = errno; free(text); close(fd); errno = e; return NULL; }
        if (!got) break;
        if (memchr(text + n, 0, (size_t)got)) { free(text); close(fd); errno = EILSEQ; return NULL; }
        n += (size_t)got;
    }
    close(fd); if (!text) { errno = ENOMEM; return NULL; }
    text[n] = 0; *size = n; f->existed = true; return text;
}
static bool text_file_same(struct text_file* f) {
    struct stat st; if (stat(f->path, &st)) return errno == ENOENT && !f->existed;
    if (!f->existed || !S_ISREG(st.st_mode) || st.st_ino != f->seen.st_ino || st.st_size != f->seen.st_size || st.st_mtim.tv_sec != f->seen.st_mtim.tv_sec || st.st_mtim.tv_nsec != f->seen.st_mtim.tv_nsec) { errno = EBUSY; return false; }
    return true;
}
/* false: errno, EBUSY when the file changed since it was read. The old contents stay on every failure. */
static bool text_file_save(struct text_file* f, const char* text, size_t size) {
    if (!text_file_same(f)) return false;
    char target[PATH_MAX], temporary[PATH_MAX]; if (!f->existed || !realpath(f->path, target)) strcpy(target, f->path);     /* a link keeps pointing to its file */
    if (snprintf(temporary, sizeof(temporary), "%s.aurora-XXXXXX", target) >= (int)sizeof(temporary)) { errno = ENAMETOOLONG; return false; }
    int fd = mkstemp(temporary); if (fd < 0) return false;
    bool good = true; size_t done = 0; mode_t mode = 0644;
    if (f->existed) mode = f->seen.st_mode & 0777;
    struct stat st; if (fstat(fd, &st)) good = false;
    else if ((st.st_mode & 0777) != mode && fchmod(fd, mode)) good = false;     /* a filesystem with fixed permissions needs no chmod when they already match */
    while (good && done < size) { ssize_t n = write(fd, text + done, size - done); if (n < 0 && errno == EINTR) continue; if (n <= 0) { if (!n) errno = EIO; good = false; break; } done += (size_t)n; }
    if (good && fsync(fd)) good = false;
    int saved = errno; if (close(fd) && good) { good = false; saved = errno; }
    if (good && !text_file_same(f)) { good = false; saved = errno; }
    if (good && rename(temporary, target)) { good = false; saved = errno; }
    if (!good) { unlink(temporary); errno = saved; return false; }
    if (stat(f->path, &f->seen)) return false;
    f->existed = true; char* slash = strrchr(target, '/'); if (slash == target) slash[1] = 0; else if (slash) *slash = 0; else strcpy(target, ".");
    int dir = open(target, O_RDONLY | O_DIRECTORY | O_CLOEXEC); if (dir < 0) return false;
    good = !fsync(dir); saved = errno; close(dir); errno = saved; return good;
}
#endif
