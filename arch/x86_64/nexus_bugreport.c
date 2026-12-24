/* nexus-bugreport: collect what a NexusOS bug report needs into one tar archive (stab3, wave 3).
 *
 *   nexus-bugreport [-o FILE.tar | --stdout] [--no-journal]
 *
 * Default output: ./nexus-bugreport-YYYYMMDD-HHMMSS.tar (falls back to /tmp when the directory is not writable).
 * Contents (each entry only when readable; MANIFEST lists every entry and every source that could not be read):
 *   system/   uname.txt, os-release, /proc/{version,cmdline,cpuinfo,meminfo,vmstat,zoneinfo,swaps,interrupts,mounts,
 *             partitions,timer_list,uptime,loadavg,kmemleak}, process list (pid, name, state, rss), lockdown
 *   dmesg.txt the kernel log (syslog(2) READ_ALL; needs CAP_SYSLOG unless kernel.dmesg_restrict=0)
 *   journal/  the *.journal files of /var/log/journal (the nexusd journal), the last 4 MiB of each (--no-journal leaves them out)
 *   crash/    /var/log/nexus-crash/ and /nexus/crash/ reports (the .txt files, LATEST and user reports; never pstore.bin or cores)
 * Nothing from home directories is collected. Exit status 0 on success, 1 when the archive could not be written. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static int out_fd = -1;
static char manifest[65536]; static size_t manifest_length;
static void note(const char* format, const char* a, const char* b) {
    int n = snprintf(manifest + manifest_length, sizeof(manifest) - manifest_length, format, a, b);
    if (n > 0 && manifest_length + (size_t)n < sizeof(manifest)) manifest_length += (size_t)n;
}
static int write_all(const void* data, size_t size) {
    const char* p = data;
    while (size) { ssize_t n = write(out_fd, p, size); if (n < 0) { if (errno == EINTR) continue; return -1; } p += n; size -= (size_t)n; }
    return 0;
}
/* One ustar entry (regular file, mode 0644, owner 0). */
static int tar_add(const char* name, const void* data, size_t size) {
    unsigned char h[512]; memset(h, 0, sizeof(h));
    const char* prefix = "nexus-bugreport/"; char full[300]; snprintf(full, sizeof(full), "%s%s", prefix, name);
    if (strlen(full) > 99) { size_t cut = strlen(full) - 99; snprintf((char*)h, 100, "%s", full + cut); } else memcpy(h, full, strlen(full));
    snprintf((char*)h + 100, 8, "%07o", 0644); snprintf((char*)h + 108, 8, "%07o", 0); snprintf((char*)h + 116, 8, "%07o", 0);
    snprintf((char*)h + 124, 12, "%011lo", (unsigned long)size); snprintf((char*)h + 136, 12, "%011lo", (unsigned long)time(NULL));
    h[156] = '0'; memcpy(h + 257, "ustar", 6); memcpy(h + 263, "00", 2);
    memset(h + 148, ' ', 8); unsigned sum = 0; for (unsigned i = 0; i < 512; i++) sum += h[i];
    snprintf((char*)h + 148, 8, "%06o", sum); h[155] = ' ';
    if (write_all(h, 512) || write_all(data, size)) return -1;
    static const char zeros[512];
    return (size % 512) ? write_all(zeros, 512 - size % 512) : 0;
}
static char* read_file(const char* path, size_t limit, size_t* size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return NULL;
    struct stat st; if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (size_t)st.st_size > limit) lseek(fd, st.st_size - (off_t)limit, SEEK_SET);   /* the tail */
    size_t cap = 65536, n = 0; char* data = malloc(cap);
    while (data) {
        if (n == cap) { if (cap >= limit) break; cap *= 2; char* bigger = realloc(data, cap); if (!bigger) break; data = bigger; }
        ssize_t r = read(fd, data + n, cap - n); if (r < 0 && errno == EINTR) continue; if (r <= 0) break; n += (size_t)r;
    }
    close(fd); *size = n; return data;
}
static void add_file(const char* source, const char* name, size_t limit) {
    size_t size = 0; char* data = read_file(source, limit, &size);
    if (!data) { note("missing %s (%s)\n", source, strerror(errno)); return; }
    if (tar_add(name, data, size)) note("write error %s%s\n", name, ""); else note("%s <- %s\n", name, source);
    free(data);
}
static void add_text(const char* name, const char* text) { if (tar_add(name, text, strlen(text))) note("write error %s%s\n", name, ""); else note("%s%s (generated)\n", name, ""); }
static void add_dir(const char* dir, const char* into, int depth) {
    DIR* d = opendir(dir); if (!d) { note("missing %s (%s)\n", dir, strerror(errno)); return; }
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char path[512], name[512]; snprintf(path, sizeof(path), "%s/%s", dir, e->d_name); snprintf(name, sizeof(name), "%s/%s", into, e->d_name);
        struct stat st; if (lstat(path, &st)) continue;
        if (S_ISDIR(st.st_mode)) { if (depth) add_dir(path, name, depth - 1); continue; }
        if (!S_ISREG(st.st_mode) || !strcmp(e->d_name, "pstore.bin") || !strncmp(e->d_name, "core", 4)) continue;
        add_file(path, name, 4 << 20);
    }
    closedir(d);
}
static void processes(void) {
    static char text[262144]; size_t n = 0;
    n += (size_t)snprintf(text + n, sizeof(text) - n, "%-8s %-6s %-10s %s\n", "PID", "STATE", "RSS_KB", "NAME");
    DIR* d = opendir("/proc"); if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) && n < sizeof(text) - 256) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[300]; snprintf(path, sizeof(path), "/proc/%s/status", e->d_name);
        size_t size = 0; char* s = read_file(path, 16384, &size); if (!s) continue;
        char name[64] = "?", state[16] = "?", rss[32] = "0";
        for (char* line = strtok(s, "\n"); line; line = strtok(NULL, "\n")) {
            if (!strncmp(line, "Name:", 5)) sscanf(line + 5, "%63s", name);
            else if (!strncmp(line, "State:", 6)) sscanf(line + 6, "%15s", state);
            else if (!strncmp(line, "VmRSS:", 6)) sscanf(line + 6, "%31s", rss);
        }
        free(s);
        n += (size_t)snprintf(text + n, sizeof(text) - n, "%-8s %-6s %-10s %s\n", e->d_name, state, rss, name);
    }
    closedir(d);
    add_text("system/processes.txt", text);
}
int main(int argc, char** argv) {
    const char* output = NULL; int to_stdout = 0, journal = 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) output = argv[++i];
        else if (!strcmp(argv[i], "--stdout")) to_stdout = 1;
        else if (!strcmp(argv[i], "--no-journal")) journal = 0;
        else { fprintf(stderr, "usage: nexus-bugreport [-o FILE.tar | --stdout] [--no-journal]\n"); return 2; }
    }
    char stamp[32], path[512]; time_t now = time(NULL); struct tm tm; gmtime_r(&now, &tm); strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    if (to_stdout) out_fd = 1;
    else {
        if (!output) { snprintf(path, sizeof(path), "nexus-bugreport-%s.tar", stamp); output = path; }
        out_fd = open(output, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (out_fd < 0 && !strchr(output, '/')) { static char fallback[600]; snprintf(fallback, sizeof(fallback), "/tmp/%s", output); output = fallback; out_fd = open(output, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600); }
        if (out_fd < 0) { fprintf(stderr, "nexus-bugreport: cannot write %s: %s\n", output, strerror(errno)); return 1; }
    }
    note("nexus-bugreport %s UTC%s\n", stamp, "");
    struct utsname u; char text[1024];
    if (!uname(&u)) { snprintf(text, sizeof(text), "%s %s %s %s %s\n", u.sysname, u.nodename, u.release, u.version, u.machine); add_text("system/uname.txt", text); }
    static const char* const files[] = {"/proc/version", "/proc/cmdline", "/proc/cpuinfo", "/proc/meminfo", "/proc/vmstat", "/proc/zoneinfo",
        "/proc/swaps", "/proc/interrupts", "/proc/mounts", "/proc/partitions", "/proc/timer_list", "/proc/uptime", "/proc/loadavg",
        "/proc/kmemleak", "/sys/kernel/security/lockdown", "/etc/os-release", "/proc/sys/kernel/tainted"};
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        char name[128]; const char* leaf = files[i] + 1; snprintf(name, sizeof(name), "system/%s", leaf);
        for (char* p = name + 7; *p; p++) if (*p == '/' && strncmp(name + 7, "proc/", 5)) *p = '_';
        add_file(files[i], name, 1 << 20);
    }
    processes();
    int size = klogctl(10, NULL, 0);   /* SYSLOG_ACTION_SIZE_BUFFER */
    if (size < 65536) size = 1 << 20;
    char* log = malloc((size_t)size + 1); int got = log ? klogctl(3, log, size) : -1;   /* SYSLOG_ACTION_READ_ALL */
    if (got >= 0) { log[got] = 0; add_text("dmesg.txt", log); }
    else { snprintf(text, sizeof(text), "dmesg not readable: %s (needs CAP_SYSLOG or kernel.dmesg_restrict=0)\n", strerror(errno)); add_text("dmesg.txt", text); }
    free(log);
    if (journal) add_dir("/var/log/journal", "journal", 1);
    add_dir("/var/log/nexus-crash", "crash/var-log-nexus-crash", 1);
    add_dir("/nexus/crash", "crash/nexus-crash", 1);
    add_text("MANIFEST", manifest);
    static const char end[1024];
    if (write_all(end, sizeof(end)) || (!to_stdout && close(out_fd))) { fprintf(stderr, "nexus-bugreport: write error: %s\n", strerror(errno)); return 1; }
    if (!to_stdout) printf("nexus-bugreport: wrote %s\n", output);
    return 0;
}
