/* alsaprobe (tests: test_x64_android.py --audio, the launcher's "alsa" action): opens the PCMs Waydroid's audio HAL
 * uses through Android's own alsa-lib (/vendor/lib64/libasound.so) and prints alsa-lib's errors, first as root, then as
 * audioserver (uid 1041, group audio) as the HAL runs. Built with the Android NDK; put at /vendor/bin/alsaprobe so the
 * vendor linker namespace reaches libasound. */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef void (*error_handler)(const char* file, int line, const char* function, int err, const char* fmt, ...);
static int (*pcm_open)(void**, const char*, int, int);
static int (*pcm_close)(void*);
static const char* (*error_text)(int);
static int (*set_handler)(error_handler);

static void handler(const char* file, int line, const char* function, int err, const char* fmt, ...) {
    va_list list; va_start(list, fmt);
    printf("alsa-lib %s:%d %s: ", file ? file : "?", line, function ? function : "?");
    vprintf(fmt, list); va_end(list);
    if (err) printf(" (%s)", strerror(err > 0 ? err : -err));
    printf("\n");
}
static void node(const char* path) {
    struct stat st; int got = stat(path, &st);
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    printf("open %s: %s (mode %o uid %d gid %d)\n", path, fd >= 0 ? "ok" : strerror(errno),
           got ? 0 : (unsigned)st.st_mode, got ? -1 : (int)st.st_uid, got ? -1 : (int)st.st_gid);
    if (fd >= 0) close(fd);
}
static void probe(const char* who) {
    printf("-- as %s (uid %d gid %d)\n", who, getuid(), getgid());
    node("/dev/snd/controlC0"); node("/dev/snd/pcmC0D0p");
    const char* names[] = {"pulse", "hw:0,0", "plughw:0,0", "default"};
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); i++) {
        void* pcm = NULL; int r = pcm_open(&pcm, names[i], 0, 1);   /* playback, SND_PCM_NONBLOCK */
        printf("snd_pcm_open %s: %d %s\n", names[i], r, r < 0 ? error_text(r) : "ok");
        if (pcm) pcm_close(pcm);
    }
    fflush(stdout);
}
int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    void* lib = dlopen("libasound.so", RTLD_NOW);
    if (!lib) { printf("dlopen libasound.so: %s\n", dlerror()); return 1; }
    pcm_open = dlsym(lib, "snd_pcm_open"); pcm_close = dlsym(lib, "snd_pcm_close");
    error_text = dlsym(lib, "snd_strerror"); set_handler = dlsym(lib, "snd_lib_error_set_handler");
    if (!pcm_open || !pcm_close || !error_text || !set_handler) { printf("libasound.so lacks symbols\n"); return 1; }
    set_handler(handler);
    probe("root");
    gid_t audio[] = {1005};
    if (setgroups(1, audio) || setresgid(1005, 1005, 1005) || setresuid(1041, 1041, 1041)) { printf("drop to audioserver: %s\n", strerror(errno)); return 1; }
    probe("audioserver");
    return 0;
}
