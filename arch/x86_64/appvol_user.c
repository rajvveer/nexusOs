/* /bin/appvoltest: per-application volume end to end (tests/test_aurora_appvolume.py), with the unmodified Debian alsa-lib.
 *   appvoltest suite          two programs play at once (/bin/appvoltest-a: 440 Hz, /bin/appvoltest-b: 1000 Hz); their
 *                             substreams' volume elements, owners (/proc/asound), control events; A is turned down to
 *                             25 % through Aurora (control socket, remembered), B muted through ALSA; hostile writes;
 *                             a new run of A gets its remembered 25 % from Aurora. "[64] APPVOL ..." lines, RESULT.
 *   appvoltest play HZ SECONDS  play a sine (amplitude 8000, 48 kHz stereo) on hw:0,0 */
#define _GNU_SOURCE
#include <alloca.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* alsa-lib (Debian's libasound.so.2, linked from out/chrome-root; no development headers here): what this test uses */
typedef struct _snd_pcm snd_pcm_t; typedef struct _snd_ctl snd_ctl_t; typedef struct _snd_ctl_elem_id snd_ctl_elem_id_t;
typedef struct _snd_ctl_elem_value snd_ctl_elem_value_t; typedef struct _snd_ctl_elem_info snd_ctl_elem_info_t; typedef struct _snd_ctl_event snd_ctl_event_t;
typedef long snd_pcm_sframes_t; typedef unsigned long snd_pcm_uframes_t;
enum { SND_PCM_STREAM_PLAYBACK = 0, SND_PCM_FORMAT_S16_LE = 2, SND_PCM_ACCESS_RW_INTERLEAVED = 3, SND_CTL_NONBLOCK = 1, SND_CTL_ELEM_IFACE_MIXER = 2, SND_CTL_ELEM_IFACE_PCM = 3,
       SND_CTL_EVENT_ELEM = 0, SND_CTL_EVENT_MASK_VALUE = 1, SND_CTL_EVENT_MASK_INFO = 2 };
int snd_pcm_open(snd_pcm_t** pcm, const char* name, int stream, int mode);
int snd_pcm_set_params(snd_pcm_t* pcm, int format, int access, unsigned channels, unsigned rate, int soft_resample, unsigned latency);
snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t* pcm, const void* buffer, snd_pcm_uframes_t size);
int snd_pcm_recover(snd_pcm_t* pcm, int err, int silent); int snd_pcm_drain(snd_pcm_t* pcm); int snd_pcm_close(snd_pcm_t* pcm);
const char* snd_strerror(int errnum);
int snd_ctl_open(snd_ctl_t** ctl, const char* name, int mode); int snd_ctl_close(snd_ctl_t* ctl); int snd_ctl_subscribe_events(snd_ctl_t* ctl, int subscribe);
int snd_ctl_read(snd_ctl_t* ctl, snd_ctl_event_t* event); int snd_ctl_poll_descriptors(snd_ctl_t* ctl, struct pollfd* pfds, unsigned space);
size_t snd_ctl_elem_id_sizeof(void); size_t snd_ctl_elem_value_sizeof(void); size_t snd_ctl_elem_info_sizeof(void); size_t snd_ctl_event_sizeof(void);
void snd_ctl_elem_id_set_interface(snd_ctl_elem_id_t* id, int iface); void snd_ctl_elem_id_set_name(snd_ctl_elem_id_t* id, const char* name);
void snd_ctl_elem_id_set_index(snd_ctl_elem_id_t* id, unsigned index);
void snd_ctl_elem_info_set_id(snd_ctl_elem_info_t* info, const snd_ctl_elem_id_t* id); int snd_ctl_elem_info(snd_ctl_t* ctl, snd_ctl_elem_info_t* info);
int snd_ctl_elem_info_is_inactive(const snd_ctl_elem_info_t* info);
void snd_ctl_elem_value_set_id(snd_ctl_elem_value_t* v, const snd_ctl_elem_id_t* id); int snd_ctl_elem_read(snd_ctl_t* ctl, snd_ctl_elem_value_t* v);
int snd_ctl_elem_write(snd_ctl_t* ctl, snd_ctl_elem_value_t* v);
long snd_ctl_elem_value_get_integer(const snd_ctl_elem_value_t* v, unsigned idx); void snd_ctl_elem_value_set_integer(snd_ctl_elem_value_t* v, unsigned idx, long value);
int snd_ctl_event_get_type(const snd_ctl_event_t* e); unsigned snd_ctl_event_elem_get_mask(const snd_ctl_event_t* e); const char* snd_ctl_event_elem_get_name(const snd_ctl_event_t* e);
#define ALSA_ALLOCA(kind, var) do { (var) = alloca(kind##_sizeof()); memset((var), 0, kind##_sizeof()); } while (0)
#define snd_ctl_elem_id_alloca(p) ALSA_ALLOCA(snd_ctl_elem_id, *(p))
#define snd_ctl_elem_value_alloca(p) ALSA_ALLOCA(snd_ctl_elem_value, *(p))
#define snd_ctl_elem_info_alloca(p) ALSA_ALLOCA(snd_ctl_elem_info, *(p))
#define snd_ctl_event_alloca(p) ALSA_ALLOCA(snd_ctl_event, *(p))

static int failures, passes;static void check(const char* name, bool ok, const char* detail) {
    if (ok) passes++; else failures++;
    printf("[64] APPVOL %s %s%s%s\n", ok ? "PASS" : "FAIL", name, detail ? " : " : "", detail ? detail : ""); fflush(stdout);
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + t.tv_nsec / 1e9; }

static int play(double hz, double seconds) {
    snd_pcm_t* pcm; int r = snd_pcm_open(&pcm, "hw:0,0", SND_PCM_STREAM_PLAYBACK, 0);
    if (r < 0) { fprintf(stderr, "appvoltest play: open: %s\n", snd_strerror(r)); return 2; }
    if ((r = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 0, 200000)) < 0) { fprintf(stderr, "appvoltest play: params: %s\n", snd_strerror(r)); return 2; }
    static int16_t frames[480 * 2]; double phase = 0, step = 2 * M_PI * hz / 48000; long total = (long)(seconds * 48000);
    printf("[64] APPVOL playing hz=%.0f pid=%ld\n", hz, (long)getpid()); fflush(stdout);
    for (long done = 0; done < total; done += 480) {
        for (int i = 0; i < 480; i++) { int16_t v = (int16_t)(8000 * sin(phase)); phase += step; frames[2 * i] = frames[2 * i + 1] = v; }
        snd_pcm_sframes_t n = snd_pcm_writei(pcm, frames, 480);
        if (n < 0) { n = snd_pcm_recover(pcm, (int)n, 1); if (n < 0) { fprintf(stderr, "appvoltest play: %s\n", snd_strerror((int)n)); break; } }
    }
    snd_pcm_drain(pcm); snd_pcm_close(pcm); return 0;
}
static pid_t start(const char* program, const char* hz, const char* seconds) {
    pid_t pid = fork(); if (pid == 0) { execl(program, program, "play", hz, seconds, (char*)NULL); _exit(127); }
    return pid;
}
/* the substream a pid owns (/proc/asound/card0/pcm0p/subN/status), -1 if none */
static int substream_of(pid_t pid, char* state, size_t size) {
    for (int sub = 0; sub < 8; sub++) {
        char path[64], text[512]; snprintf(path, sizeof(path), "/proc/asound/card0/pcm0p/sub%d/status", sub);
        FILE* f = fopen(path, "re"); if (!f) continue; size_t n = fread(text, 1, sizeof(text) - 1, f); fclose(f); text[n] = 0;
        const char* p = strstr(text, "owner_pid"); if (!p) continue; p = strchr(p, ':');
        if (p && strtol(p + 1, NULL, 10) == pid) { if (state) { const char* s = strstr(text, "state: "); snprintf(state, size, "%.12s", s ? s + 7 : "?"); state[strcspn(state, "\n")] = 0; } return sub; }
    }
    return -1;
}
static int volume_of(snd_ctl_t* ctl, int sub, int* left, int* right, bool* inactive) {
    snd_ctl_elem_id_t* id; snd_ctl_elem_value_t* v; snd_ctl_elem_info_t* info;
    snd_ctl_elem_id_alloca(&id); snd_ctl_elem_value_alloca(&v); snd_ctl_elem_info_alloca(&info);
    snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_PCM); snd_ctl_elem_id_set_name(id, "PCM Playback Volume"); snd_ctl_elem_id_set_index(id, (unsigned)sub);
    snd_ctl_elem_info_set_id(info, id); int r = snd_ctl_elem_info(ctl, info); if (r < 0) return r;
    if (inactive) *inactive = snd_ctl_elem_info_is_inactive(info);
    snd_ctl_elem_value_set_id(v, id); if ((r = snd_ctl_elem_read(ctl, v)) < 0) return r;
    *left = (int)snd_ctl_elem_value_get_integer(v, 0); *right = (int)snd_ctl_elem_value_get_integer(v, 1); return 0;
}
static int set_volume(snd_ctl_t* ctl, int sub, long left, long right) {
    snd_ctl_elem_id_t* id; snd_ctl_elem_value_t* v; snd_ctl_elem_id_alloca(&id); snd_ctl_elem_value_alloca(&v);
    snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_PCM); snd_ctl_elem_id_set_name(id, "PCM Playback Volume"); snd_ctl_elem_id_set_index(id, (unsigned)sub);
    snd_ctl_elem_value_set_id(v, id); snd_ctl_elem_value_set_integer(v, 0, left); snd_ctl_elem_value_set_integer(v, 1, right);
    return snd_ctl_elem_write(ctl, v);
}
/* control events for "PCM Playback Volume" within seconds; returns the number seen, counts INFO/VALUE masks */
static int events(snd_ctl_t* ctl, double seconds, int* info, int* value) {
    snd_ctl_event_t* e; snd_ctl_event_alloca(&e); int n = 0; double end = now() + seconds;
    while (now() < end) {
        struct pollfd pf; snd_ctl_poll_descriptors(ctl, &pf, 1); poll(&pf, 1, 100);
        while (snd_ctl_read(ctl, e) > 0) {
            if (snd_ctl_event_get_type(e) != SND_CTL_EVENT_ELEM || strcmp(snd_ctl_event_elem_get_name(e), "PCM Playback Volume")) continue;
            unsigned mask = snd_ctl_event_elem_get_mask(e); n++; if (mask & SND_CTL_EVENT_MASK_INFO) (*info)++; if (mask & SND_CTL_EVENT_MASK_VALUE) (*value)++;
        }
    }
    return n;
}
static int aurora_ctl(const char* args) {   /* aurora-app ctl ARGS... */
    char command[256]; snprintf(command, sizeof(command), "/bin/aurora-app ctl %s", args);
    int status = system(command); return WIFEXITED(status) ? WEXITSTATUS(status) : 99;
}
static int suite(void) {
    snd_ctl_t* ctl; char text[256];
    int r = snd_ctl_open(&ctl, "hw:0", SND_CTL_NONBLOCK); check("control device opens", r == 0, r ? snd_strerror(r) : NULL); if (r) goto end;
    check("events: subscribe", snd_ctl_subscribe_events(ctl, 1) == 0, NULL);
    { snd_ctl_t* other; snd_ctl_event_t* e; snd_ctl_event_alloca(&e);   /* reading without a subscription: EBADFD, as Linux */
      if (!snd_ctl_open(&other, "hw:0", SND_CTL_NONBLOCK)) { r = snd_ctl_read(other, e); snprintf(text, sizeof(text), "%d", r); check("read without subscribing is refused (EBADFD)", r == -EBADFD, text); snd_ctl_close(other); } }
    { int l, rr; bool inactive = false; r = volume_of(ctl, 7, &l, &rr, &inactive);
      check("an unused substream's volume element exists and is inactive", r == 0 && inactive && l == 100, NULL);
      r = set_volume(ctl, 7, 50, 50); snprintf(text, sizeof(text), "%d", r); check("writing an inactive element: EPERM", r == -EPERM, text); }
    pid_t a = start("/bin/appvoltest-a", "440", "10"), b = start("/bin/appvoltest-b", "1000", "10");
    int info = 0, value = 0; events(ctl, 1.5, &info, &value);
    snprintf(text, sizeof(text), "info events=%d", info); check("two substreams opening send INFO events", info >= 2, text);
    char state[16] = ""; int sa = substream_of(a, state, sizeof(state)), sb = substream_of(b, NULL, 0);
    snprintf(text, sizeof(text), "A sub=%d (%s) B sub=%d", sa, state, sb); check("/proc/asound names each program's substream (owner_pid)", sa >= 0 && sb >= 0 && sa != sb, text);
    if (sa < 0 || sb < 0) goto end;
    { int l, rr; bool inactive = true; check("both play at 100 %", !volume_of(ctl, sa, &l, &rr, &inactive) && l == 100 && !inactive && !volume_of(ctl, sb, &l, &rr, NULL) && l == 100, NULL); }
    double t0 = now(); while (now() - t0 < 2.5) usleep(50000);
    printf("[64] APPVOL phase 2: A to 25 %% through Aurora\n"); fflush(stdout);
    snprintf(text, sizeof(text), "set-app-volume card=0 sub=%d percent=25", sa);
    check("Aurora sets A's volume (set-app-volume)", aurora_ctl(text) == 0, NULL);
    t0 = now(); while (now() - t0 < 2.5) usleep(50000);
    printf("[64] APPVOL phase 3: B muted through ALSA\n"); fflush(stdout);
    r = set_volume(ctl, sb, 0, 0); check("ALSA mutes B (snd_ctl_elem_write 0)", r == 0, r ? snd_strerror(r) : NULL);
    { int l, rr; volume_of(ctl, sa, &l, &rr, NULL); int bl, br; volume_of(ctl, sb, &bl, &br, NULL);
      snprintf(text, sizeof(text), "A=%d/%d B=%d/%d", l, rr, bl, br); check("read back: A 25 %, B 0 %", l == 25 && rr == 25 && bl == 0 && br == 0, text); }
    info = value = 0; events(ctl, 0.5, &info, &value); snprintf(text, sizeof(text), "value events=%d", value); check("volume changes send VALUE events", value >= 1, text);
    r = set_volume(ctl, sa, 150, 150); snprintf(text, sizeof(text), "%d", r); check("out of range (150): EINVAL", r == -EINVAL, text);
    { char list[32]; snprintf(list, sizeof(list), "app-volumes"); check("Aurora lists the playing programs", aurora_ctl(list) == 0, NULL); }
    t0 = now(); while (now() - t0 < 2.5) usleep(50000);
    printf("[64] APPVOL phase 4: both end\n"); fflush(stdout);
    int status; waitpid(a, &status, 0); waitpid(b, &status, 0);
    { char st[16] = ""; check("closed substreams are gone from /proc/asound", substream_of(a, st, sizeof(st)) < 0, NULL);
      int l, rr; bool inactive = false; volume_of(ctl, sa, &l, &rr, &inactive); check("... and their volume elements inactive again (100 %)", inactive && l == 100, NULL); }
    /* A again: Aurora remembers 25 % for appvoltest-a and applies it when the substream opens */
    pid_t a2 = start("/bin/appvoltest-a", "440", "3"); int l2 = -1, s2 = -1; t0 = now();
    while (now() - t0 < 3) { s2 = substream_of(a2, NULL, 0); int rr; if (s2 >= 0 && !volume_of(ctl, s2, &l2, &rr, NULL) && l2 == 25) break; usleep(50000); }
    snprintf(text, sizeof(text), "sub=%d volume=%d after %.2f s", s2, l2, now() - t0); check("a new run of A gets its remembered 25 % from Aurora", l2 == 25, text);
    waitpid(a2, &status, 0);
end:
    printf("[64] APPVOL RESULT %s passed=%d failed=%d\n", failures ? "FAIL" : "PASS", passes, failures); fflush(stdout);
    return failures ? 1 : 0;
}
snd_pcm_sframes_t snd_pcm_readi(snd_pcm_t* pcm, void* buffer, snd_pcm_uframes_t size); int snd_pcm_start(snd_pcm_t* pcm);
/* appvoltest record SECONDS: record from "default" (48 kHz stereo) and report the loudest sample (tests/test_aurora_privacy.py) */
static int record(double seconds) {
    snd_pcm_t* pcm; int r = snd_pcm_open(&pcm, "default", 1 /* capture */, 0);
    if (r < 0) { printf("[64] APPVOL RECORD open failed: %s\n", snd_strerror(r)); fflush(stdout); return 1; }
    if ((r = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 200000)) < 0) { printf("[64] APPVOL RECORD params failed: %s\n", snd_strerror(r)); fflush(stdout); return 1; }
    snd_pcm_start(pcm);   /* (set_params' start threshold is the whole buffer: start now) */
    int16_t buffer[2 * 4800]; long total = 0, want = (long)(seconds * 48000); int peak = 0;
    while (total < want) {
        snd_pcm_sframes_t n = snd_pcm_readi(pcm, buffer, 4800);
        if (n < 0) { if (snd_pcm_recover(pcm, (int)n, 1) < 0) break; continue; }
        for (long i = 0; i < n * 2; i++) { int v = buffer[i] < 0 ? -buffer[i] : buffer[i]; if (total > 4800 && v > peak) peak = v; }   /* (the first 0.1 s may predate a mute) */
        total += n;
    }
    snd_pcm_close(pcm); printf("[64] APPVOL RECORD frames=%ld peak=%d\n", total, peak); fflush(stdout); return 0;
}
int main(int argc, char** argv) {
    if (argc >= 4 && !strcmp(argv[1], "play")) return play(atof(argv[2]), atof(argv[3]));
    if (argc >= 3 && !strcmp(argv[1], "record")) return record(atof(argv[2]));
    int r = suite();
    if (argc >= 3 && !strcmp(argv[2], "--stay")) for (;;) pause();
    return r;
}
