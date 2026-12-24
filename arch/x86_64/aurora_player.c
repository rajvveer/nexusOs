/* Media Player (aurora-app player FILE|FOLDER...): audio and video through Debian's FFmpeg 7.1 libraries
 * (media_install.py player: libavformat/libavcodec/libavutil/libswscale/libswresample, loaded at run time with the
 * headers of out/media-sdk) and ALSA (libasound.so.2: the kernel mixer, so System Settings' per-application volume
 * applies too). A decoding thread demuxes, decodes and writes the sound (whose position is the clock); pictures go
 * through a small queue to the window, which shows the one due now. Without sound (or without a sound card) the clock
 * is the wall clock.
 * Keys: Space play/pause, Left/Right -/+ 5 s (Shift: 30 s), Up/Down volume, M mute, F (or a double click) full screen,
 * N/P next/previous in the playlist, L shows the playlist, Esc leaves full screen. The playlist is the arguments (folders
 * add their media files, sorted); the next item starts when one ends.
 * aurora-app player --probe FILE prints what the libraries find, without a window. */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include "aurora_apps2.h"
#include "aurora_mime.h"
#include "../../kernel/window.h"
#include "../../kernel/appui.h"
#include "../../kernel/macui.h"

/* ---------------------------------------------------------------- the libraries */
#define FF_FUNCS(X) \
    X(avformat_open_input) X(avformat_find_stream_info) X(av_find_best_stream) X(av_read_frame) X(avformat_seek_file) X(avformat_close_input) \
    X(avcodec_find_decoder) X(avcodec_alloc_context3) X(avcodec_parameters_to_context) X(avcodec_open2) X(avcodec_send_packet) \
    X(avcodec_receive_frame) X(avcodec_flush_buffers) X(avcodec_free_context) X(av_packet_alloc) X(av_packet_free) X(av_packet_unref) \
    X(avcodec_get_name) X(av_frame_alloc) X(av_frame_free) X(av_frame_unref) X(av_log_set_level) X(av_channel_layout_default) \
    X(av_channel_layout_uninit) X(sws_getCachedContext) X(sws_scale) X(sws_freeContext) X(swr_alloc_set_opts2) X(swr_init) X(swr_convert) X(swr_free)
static struct {
#define DECLARE(f) __typeof__(f)* f;
    FF_FUNCS(DECLARE)
#undef DECLARE
    bool tried, ok; char why[160];
} ff;
static bool ff_load(void) {
    if (ff.tried) return ff.ok; ff.tried = true;
    static const char* const libs[] = {"libavutil.so.59", "libswresample.so.5", "libswscale.so.8", "libavcodec.so.61", "libavformat.so.61"};
    void* handles[5];
    for (int i = 0; i < 5; i++) if (!(handles[i] = dlopen(libs[i], RTLD_NOW | RTLD_GLOBAL))) { snprintf(ff.why, sizeof(ff.why), "%s is not installed (media_install.py --groups player)", libs[i]); return false; }
#define LOAD(f) for (int i = 0; i < 5 && !ff.f; i++) ff.f = (__typeof__(ff.f))dlsym(handles[i], #f); if (!ff.f) { snprintf(ff.why, sizeof(ff.why), "FFmpeg lacks %s", #f); return false; }
    FF_FUNCS(LOAD)
#undef LOAD
    ff.av_log_set_level(AV_LOG_QUIET);
    return ff.ok = true;
}
typedef struct snd_pcm snd_pcm_t;
static struct {
    int (*open)(snd_pcm_t**, const char*, int, int); int (*set_params)(snd_pcm_t*, int, int, unsigned, unsigned, int, unsigned);
    long (*writei)(snd_pcm_t*, const void*, unsigned long); int (*recover)(snd_pcm_t*, int, int); int (*delay)(snd_pcm_t*, long*);
    int (*drop)(snd_pcm_t*); int (*prepare)(snd_pcm_t*); int (*close)(snd_pcm_t*); bool tried;
} alsa;
static bool alsa_load(void) {
    if (alsa.tried) return alsa.open != NULL; alsa.tried = true;
    void* h = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL); if (!h) return false;
    alsa.set_params = (__typeof__(alsa.set_params))dlsym(h, "snd_pcm_set_params"); alsa.writei = (__typeof__(alsa.writei))dlsym(h, "snd_pcm_writei");
    alsa.recover = (__typeof__(alsa.recover))dlsym(h, "snd_pcm_recover"); alsa.delay = (__typeof__(alsa.delay))dlsym(h, "snd_pcm_delay");
    alsa.drop = (__typeof__(alsa.drop))dlsym(h, "snd_pcm_drop"); alsa.prepare = (__typeof__(alsa.prepare))dlsym(h, "snd_pcm_prepare"); alsa.close = (__typeof__(alsa.close))dlsym(h, "snd_pcm_close");
    alsa.open = (__typeof__(alsa.open))dlsym(h, "snd_pcm_open");
    if (!alsa.set_params || !alsa.writei || !alsa.recover || !alsa.delay || !alsa.drop || !alsa.prepare || !alsa.close) alsa.open = NULL;
    return alsa.open != NULL;
}
#define RATE 48000
#define MAX_W 1280
#define MAX_H 720
#define QUEUE 12

/* ---------------------------------------------------------------- shared state (decoder thread <-> window) */
struct picture { double pts; int w, h; uint32_t* px; };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static struct picture queue[QUEUE]; static int q_head, q_count;
static struct picture shown;
static bool running, stop, paused, eof, has_audio, has_video, sound_ok, playing_any; static double seek_to = -1;
static double clock_pts, clock_at; static bool clock_valid;   /* the position clock_pts was at monotonic time clock_at */
static double duration, audio_end; static int volume = 80; static bool muted;
static unsigned long frames_shown, frames_dropped; static int wake[2] = {-1, -1};
static pthread_t thread; static char info[256], error_text[256];
static int vid_w, vid_h; static double vid_fps;

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static double position_locked(void) {
    if (!clock_valid) return clock_pts;
    double p = clock_pts + (paused ? 0 : now_s() - clock_at);
    if (has_audio && sound_ok && audio_end > 0 && p > audio_end) p = audio_end;
    return p;
}
static void poke(void) { if (wake[1] >= 0) { char c = 1; if (write(wake[1], &c, 1) < 0) {} } }

/* ---------------------------------------------------------------- the decoder thread */
struct media { AVFormatContext* fmt; AVCodecContext* audio; AVCodecContext* video; int ai, vi; struct SwsContext* sws; SwrContext* swr; snd_pcm_t* pcm; };
static AVCodecContext* open_codec(AVFormatContext* fmt, int index) {
    const AVCodec* codec = ff.avcodec_find_decoder(fmt->streams[index]->codecpar->codec_id); if (!codec) return NULL;
    AVCodecContext* c = ff.avcodec_alloc_context3(codec); if (!c) return NULL;
    if (ff.avcodec_parameters_to_context(c, fmt->streams[index]->codecpar) < 0 || ff.avcodec_open2(c, codec, NULL) < 0) { ff.avcodec_free_context(&c); return NULL; }
    if (c->codec_type == AVMEDIA_TYPE_VIDEO && (c->width <= 0 || c->height <= 0 || c->width > 8192 || c->height > 8192)) { ff.avcodec_free_context(&c); return NULL; }
    return c;
}
static void close_media(struct media* m) {
    if (m->pcm) { alsa.drop(m->pcm); alsa.close(m->pcm); }
    if (m->sws) ff.sws_freeContext(m->sws); if (m->swr) ff.swr_free(&m->swr);
    if (m->audio) ff.avcodec_free_context(&m->audio); if (m->video) ff.avcodec_free_context(&m->video);
    if (m->fmt) ff.avformat_close_input(&m->fmt);
    memset(m, 0, sizeof(*m));
}
static bool open_media(const char* path, struct media* m, char* why, size_t size) {
    memset(m, 0, sizeof(*m)); m->ai = m->vi = -1;
    if (!ff_load()) { snprintf(why, size, "%s", ff.why); return false; }
    if (ff.avformat_open_input(&m->fmt, path, NULL, NULL) < 0) { snprintf(why, size, "not a media file FFmpeg can read"); m->fmt = NULL; return false; }
    if (ff.avformat_find_stream_info(m->fmt, NULL) < 0) { snprintf(why, size, "damaged media file"); close_media(m); return false; }
    m->vi = ff.av_find_best_stream(m->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    m->ai = ff.av_find_best_stream(m->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (m->vi >= 0 && (m->fmt->streams[m->vi]->disposition & AV_DISPOSITION_ATTACHED_PIC)) m->vi = -1;   /* cover art */
    if (m->vi >= 0 && !(m->video = open_codec(m->fmt, m->vi))) m->vi = -1;
    if (m->ai >= 0 && !(m->audio = open_codec(m->fmt, m->ai))) m->ai = -1;
    if (m->vi < 0 && m->ai < 0) { snprintf(why, size, "no sound or picture this player can decode"); close_media(m); return false; }
    return true;
}
static double stream_seconds(AVStream* s, int64_t t) { return t == AV_NOPTS_VALUE ? -1 : t * av_q2d(s->time_base); }
static void play_audio(struct media* m, AVFrame* f) {
    if (!m->swr) {
        AVChannelLayout stereo; ff.av_channel_layout_default(&stereo, 2);
        if (ff.swr_alloc_set_opts2(&m->swr, &stereo, AV_SAMPLE_FMT_S16, RATE, &m->audio->ch_layout, m->audio->sample_fmt, m->audio->sample_rate, 0, NULL) < 0 || ff.swr_init(m->swr) < 0) { ff.swr_free(&m->swr); return; }
    }
    if (f->sample_rate <= 0 || f->nb_samples <= 0 || f->nb_samples > 1 << 20) return;
    int out_max = (int)((int64_t)(f->nb_samples + 256) * RATE / f->sample_rate) + 1024; int16_t* out = malloc((size_t)out_max * 4); if (!out) return;
    uint8_t* planes[1] = {(uint8_t*)out};
    int n = ff.swr_convert(m->swr, planes, out_max, (const uint8_t**)f->extended_data, f->nb_samples);
    double pts = stream_seconds(m->fmt->streams[m->ai], f->best_effort_timestamp);
    if (n > 0) {
        pthread_mutex_lock(&lock); int gain = muted ? 0 : volume; pthread_mutex_unlock(&lock);
        if (gain != 100) for (int i = 0; i < n * 2; i++) out[i] = (int16_t)(out[i] * gain / 100);
        if (m->pcm) {
            long left = n; int16_t* p = out;
            while (left > 0) {
                long w = alsa.writei(m->pcm, p, (unsigned long)left);
                if (w < 0) { if (alsa.recover(m->pcm, (int)w, 1) < 0) break; continue; }
                p += w * 2; left -= w;
                pthread_mutex_lock(&lock); bool interrupt = stop || seek_to >= 0 || paused; pthread_mutex_unlock(&lock); if (interrupt) break;
            }
            long delay = 0; if (alsa.delay(m->pcm, &delay) < 0) delay = 0;
            if (pts >= 0) {
                pthread_mutex_lock(&lock);
                audio_end = pts + (double)n / RATE; clock_pts = audio_end - (double)delay / RATE; clock_at = now_s(); clock_valid = true; playing_any = true;
                pthread_mutex_unlock(&lock); poke();
            }
        }
    }
    free(out);
}
static void show_video(struct media* m, AVFrame* f) {
    double pts = stream_seconds(m->fmt->streams[m->vi], f->best_effort_timestamp);
    if (pts < 0) { pthread_mutex_lock(&lock); pts = q_count ? queue[(q_head + q_count - 1) % QUEUE].pts + (vid_fps > 0 ? 1 / vid_fps : 0.04) : position_locked(); pthread_mutex_unlock(&lock); }
    int w = f->width, h = f->height; if (w <= 0 || h <= 0) return;
    if (w > MAX_W || h > MAX_H) { if ((long)w * MAX_H > (long)h * MAX_W) { h = (int)((long)h * MAX_W / w); w = MAX_W; } else { w = (int)((long)w * MAX_H / h); h = MAX_H; } }
    w &= ~1; h &= ~1; if (w < 2) w = 2; if (h < 2) h = 2;
    m->sws = ff.sws_getCachedContext(m->sws, f->width, f->height, (enum AVPixelFormat)f->format, w, h, AV_PIX_FMT_BGRA, SWS_BILINEAR, NULL, NULL, NULL);
    if (!m->sws) return;
    pthread_mutex_lock(&lock);
    while (q_count == QUEUE && !stop && seek_to < 0) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); t.tv_nsec += 20000000; if (t.tv_nsec >= 1000000000) { t.tv_sec++; t.tv_nsec -= 1000000000; } pthread_cond_timedwait(&changed, &lock, &t); }
    if (stop || seek_to >= 0) { pthread_mutex_unlock(&lock); return; }
    struct picture* slot = &queue[(q_head + q_count) % QUEUE]; pthread_mutex_unlock(&lock);
    if (!slot->px || slot->w != w || slot->h != h) { free(slot->px); slot->px = malloc((size_t)w * h * 4); slot->w = w; slot->h = h; if (!slot->px) return; }
    uint8_t* dst[4] = {(uint8_t*)slot->px, NULL, NULL, NULL}; int stride[4] = {w * 4, 0, 0, 0};
    ff.sws_scale(m->sws, (const uint8_t* const*)f->data, f->linesize, 0, f->height, dst, stride);
    for (size_t i = 0; i < (size_t)w * h; i++) slot->px[i] |= 0xff000000u;
    slot->pts = pts;
    pthread_mutex_lock(&lock); q_count++; if (!clock_valid && (!has_audio || !sound_ok)) { clock_pts = pts; clock_at = now_s(); clock_valid = true; } playing_any = true; pthread_mutex_unlock(&lock); poke();
}
static void decode_packet(struct media* m, AVCodecContext* c, AVPacket* pkt, AVFrame* f) {
    if (ff.avcodec_send_packet(c, pkt) < 0 && pkt) return;
    while (ff.avcodec_receive_frame(c, f) >= 0) {
        if (c == m->audio) play_audio(m, f); else show_video(m, f);
        ff.av_frame_unref(f);
        pthread_mutex_lock(&lock); bool interrupt = stop || seek_to >= 0; pthread_mutex_unlock(&lock); if (interrupt) break;
    }
}
static char current_path[PATH_MAX];
static void* decoder(void* arg) {
    (void)arg; struct media m; char why[200];
    if (!open_media(current_path, &m, why, sizeof(why))) { pthread_mutex_lock(&lock); snprintf(error_text, sizeof(error_text), "%s", why); eof = true; running = false; pthread_mutex_unlock(&lock); poke(); return NULL; }
    if (m.audio && alsa_load() && alsa.open(&m.pcm, "default", 0, 0) >= 0) {
        if (alsa.set_params(m.pcm, 2 /* S16_LE */, 3 /* RW_INTERLEAVED */, 2, RATE, 1, 400000) < 0) { alsa.close(m.pcm); m.pcm = NULL; }
    }
    pthread_mutex_lock(&lock);
    has_audio = m.audio != NULL; has_video = m.video != NULL; sound_ok = m.pcm != NULL;
    duration = m.fmt->duration != AV_NOPTS_VALUE ? m.fmt->duration / (double)AV_TIME_BASE : 0;
    vid_w = m.video ? m.video->width : 0; vid_h = m.video ? m.video->height : 0; vid_fps = m.vi >= 0 ? av_q2d(m.fmt->streams[m.vi]->avg_frame_rate) : 0;
    snprintf(info, sizeof(info), "%s%s%s%s", m.video ? ff.avcodec_get_name(m.video->codec_id) : "", m.video && m.audio ? " + " : "", m.audio ? ff.avcodec_get_name(m.audio->codec_id) : "", m.audio && !m.pcm ? " (no sound card)" : "");
    if (!has_audio || !sound_ok) { clock_valid = false; clock_pts = 0; }
    pthread_mutex_unlock(&lock);
    printf("[64] AURORA PLAYER OPEN path=%s duration=%.2f video=%dx%d@%.2f vcodec=%s audio=%s acodec=%s sound=%d\n", current_path, duration, vid_w, vid_h, vid_fps,
           m.video ? ff.avcodec_get_name(m.video->codec_id) : "-", m.audio ? "yes" : "no", m.audio ? ff.avcodec_get_name(m.audio->codec_id) : "-", sound_ok);
    fflush(stdout); poke();
    AVPacket* pkt = ff.av_packet_alloc(); AVFrame* f = ff.av_frame_alloc(); bool demux_done = false;
    while (pkt && f) {
        pthread_mutex_lock(&lock);
        if (paused && m.pcm) { pthread_mutex_unlock(&lock); alsa.drop(m.pcm); alsa.prepare(m.pcm); pthread_mutex_lock(&lock); }   /* silence now */
        while (paused && !stop && seek_to < 0) pthread_cond_wait(&changed, &lock);
        bool quit = stop; double target = seek_to; pthread_mutex_unlock(&lock);
        if (quit) break;
        if (target >= 0) {
            int64_t ts = (int64_t)(target * AV_TIME_BASE);
            ff.avformat_seek_file(m.fmt, -1, INT64_MIN, ts, INT64_MAX, 0);
            if (m.audio) ff.avcodec_flush_buffers(m.audio); if (m.video) ff.avcodec_flush_buffers(m.video);
            if (m.pcm) { alsa.drop(m.pcm); alsa.prepare(m.pcm); }
            pthread_mutex_lock(&lock); q_head = q_count = 0; seek_to = -1; clock_pts = target; clock_at = now_s(); clock_valid = false; audio_end = 0; eof = false; demux_done = false;
            pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock);
            printf("[64] AURORA PLAYER SEEK to=%.2f\n", target); fflush(stdout); continue;
        }
        if (demux_done) {   /* drained: wait for the end (or a seek) */
            pthread_mutex_lock(&lock); eof = true; struct timespec t; clock_gettime(CLOCK_REALTIME, &t); t.tv_sec += 1; pthread_cond_timedwait(&changed, &lock, &t); pthread_mutex_unlock(&lock); continue;
        }
        int r = ff.av_read_frame(m.fmt, pkt);
        if (r < 0) {   /* end of file: flush the decoders */
            if (m.audio) decode_packet(&m, m.audio, NULL, f); if (m.video) decode_packet(&m, m.video, NULL, f);
            demux_done = true; continue;
        }
        if (pkt->stream_index == m.ai && m.audio) decode_packet(&m, m.audio, pkt, f);
        else if (pkt->stream_index == m.vi && m.video) decode_packet(&m, m.video, pkt, f);
        ff.av_packet_unref(pkt);
    }
    if (pkt) ff.av_packet_free(&pkt); if (f) ff.av_frame_free(&f);
    close_media(&m);
    pthread_mutex_lock(&lock); running = false; pthread_mutex_unlock(&lock); poke();
    return NULL;
}

/* ---------------------------------------------------------------- playlist and control */
#define LIST 256
static char* playlist[LIST]; static int list_count, list_index = -1; static bool show_list;
static int volume_drag; static double last_report;
static bool media_name(const char* name) {
    static const char* const ext[] = {".mp3", ".ogg", ".oga", ".opus", ".flac", ".wav", ".m4a", ".aac", ".mp4", ".m4v", ".mkv", ".webm", ".avi", ".mov", ".mpg", ".mpeg", ".ogv"};
    size_t n = strlen(name); for (unsigned i = 0; i < sizeof(ext) / sizeof(*ext); i++) { size_t k = strlen(ext[i]); if (n > k && !strcasecmp(name + n - k, ext[i])) return true; } return false;
}
static int by_name(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }
static void add_path(const char* path) {
    char real[PATH_MAX]; struct stat st; if (!realpath(path, real) || stat(real, &st)) { printf("[64] AURORA PLAYER ERROR path=%s why=%s\n", path, strerror(errno)); return; }
    if (!S_ISDIR(st.st_mode)) { if (list_count < LIST) playlist[list_count++] = strdup(real); return; }
    DIR* d = opendir(real); if (!d) return; int first = list_count; struct dirent* e;
    while ((e = readdir(d)) && list_count < LIST) if (e->d_name[0] != '.' && media_name(e->d_name)) { char full[PATH_MAX]; if (snprintf(full, sizeof(full), "%s/%s", real, e->d_name) < (int)sizeof(full)) playlist[list_count++] = strdup(full); }
    closedir(d); qsort(playlist + first, (size_t)(list_count - first), sizeof(*playlist), by_name);
}
static void stop_playback(void) {
    pthread_mutex_lock(&lock); bool was = running || thread; stop = true; pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock);
    if (was && thread) { pthread_join(thread, NULL); thread = 0; }
    pthread_mutex_lock(&lock); stop = false; running = false; q_head = q_count = 0; paused = false; eof = false; seek_to = -1; clock_valid = false; clock_pts = 0; audio_end = 0; duration = 0; playing_any = false; pthread_mutex_unlock(&lock);
}
static void start(int index) {
    stop_playback(); if (index < 0 || index >= list_count) return;
    list_index = index; snprintf(current_path, sizeof(current_path), "%s", playlist[index]); error_text[0] = info[0] = 0; frames_shown = frames_dropped = 0;
    free(shown.px); memset(&shown, 0, sizeof(shown)); has_audio = has_video = false;
    const char* base = strrchr(current_path, '/'); char t[300]; snprintf(t, sizeof(t), "%s - Media Player", base ? base + 1 : current_path); aurora_app_set_title(t);
    running = true; if (pthread_create(&thread, NULL, decoder, NULL)) { running = false; thread = 0; snprintf(error_text, sizeof(error_text), "cannot start the decoder"); }
    printf("[64] AURORA PLAYER PLAYING index=%d of %d path=%s\n", index + 1, list_count, current_path); fflush(stdout);
}
static void toggle_pause(void) {
    pthread_mutex_lock(&lock);
    if (!paused) { clock_pts = position_locked(); clock_at = now_s(); paused = true; } else { clock_at = now_s(); paused = false; if (has_audio && sound_ok) clock_valid = false; }
    bool p = paused; double at = clock_pts; pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock);
    printf("[64] AURORA PLAYER %s at=%.2f\n", p ? "PAUSED" : "RESUMED", at); fflush(stdout);
}
static void seek(double to) {
    pthread_mutex_lock(&lock); if (duration > 0 && to > duration - 0.5) to = duration - 0.5; if (to < 0) to = 0;
    seek_to = to; clock_pts = to; clock_at = now_s(); pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock);
}
static void set_volume(int v) { pthread_mutex_lock(&lock); volume = v < 0 ? 0 : v > 100 ? 100 : v; muted = false; v = volume; pthread_mutex_unlock(&lock); printf("[64] AURORA PLAYER VOLUME percent=%d\n", v); fflush(stdout); }
static void fullscreen(void) { bool on = !aurora_app_fullscreen(); aurora_app_set_fullscreen(on); printf("[64] AURORA PLAYER FULLSCREEN %s\n", on ? "on" : "off"); fflush(stdout); }
static bool tick(void) {
    if (list_index < 0) return false;
    bool redraw = false; pthread_mutex_lock(&lock);
    double pos = position_locked();
    if (!clock_valid && has_video && (!has_audio || !sound_ok) && q_count) { clock_pts = queue[q_head].pts; clock_at = now_s(); clock_valid = true; pos = clock_pts; }
    while (q_count >= 2 && queue[(q_head + 1) % QUEUE].pts <= pos) { q_head = (q_head + 1) % QUEUE; q_count--; frames_dropped++; }
    if (q_count && queue[q_head].pts <= pos + 0.01 && (clock_valid || !has_audio)) {
        struct picture* p = &queue[q_head]; struct picture t = shown; shown = *p; *p = t; q_head = (q_head + 1) % QUEUE; q_count--; frames_shown++; redraw = true;
        pthread_cond_broadcast(&changed);
    }
    bool done = !running || (eof && !q_count && (!has_audio || !sound_ok || pos >= audio_end - 0.05));
    bool alive = running; pthread_mutex_unlock(&lock);
    double t = now_s(); if (t - last_report >= 1) { last_report = t; if (alive && !paused) { printf("[64] AURORA PLAYER POSITION t=%.2f frames=%lu dropped=%lu\n", pos, frames_shown, frames_dropped); fflush(stdout); } redraw = true; }
    if (done && list_index >= 0 && thread) {
        stop_playback();   /* the decoder waits at the end for a seek: stop it, then join */
        if (error_text[0]) { printf("[64] AURORA PLAYER ERROR path=%s why=%s\n", current_path, error_text); fflush(stdout); }
        printf("[64] AURORA PLAYER ENDED index=%d frames=%lu\n", list_index + 1, frames_shown); fflush(stdout);
        if (list_index + 1 < list_count) start(list_index + 1); else { pthread_mutex_lock(&lock); running = false; pthread_mutex_unlock(&lock); }
        redraw = true;
    }
    return redraw;
}
static bool key_hook(uint32_t sym, uint32_t ch, unsigned mods) {
    bool shift = mods & AURORA_APP_SHIFT;
    if ((mods & AURORA_APP_CTRL) && (sym == XKB_KEY_w || sym == XKB_KEY_W)) { window_destroy(0); return true; }
    switch (sym) {
    case XKB_KEY_space: toggle_pause(); return true;
    case XKB_KEY_Left: case XKB_KEY_Right: { pthread_mutex_lock(&lock); double p = position_locked(); pthread_mutex_unlock(&lock); seek(p + (sym == XKB_KEY_Left ? -1 : 1) * (shift ? 30 : 5)); return true; }
    case XKB_KEY_Up: set_volume(volume + 10); return true;
    case XKB_KEY_Down: set_volume(volume - 10); return true;
    case XKB_KEY_Escape: if (aurora_app_fullscreen()) fullscreen(); return true;
    }
    if (ch == 'f' || ch == 'F') { fullscreen(); return true; }
    if (ch == 'm' || ch == 'M') { pthread_mutex_lock(&lock); muted = !muted; bool m = muted; pthread_mutex_unlock(&lock); printf("[64] AURORA PLAYER MUTE %s\n", m ? "on" : "off"); fflush(stdout); return true; }
    if (ch == 'n' || ch == 'N') { if (list_index + 1 < list_count) start(list_index + 1); return true; }
    if (ch == 'p' || ch == 'P') { if (list_index > 0) start(list_index - 1); return true; }
    if (ch == 'l' || ch == 'L') { show_list = !show_list; return true; }
    return false;
}

/* ---------------------------------------------------------------- drawing */
#define BAR 56
static void time_text(char* out, size_t size, double s) { if (s < 0) s = 0; int t = (int)s; if (t >= 3600) snprintf(out, size, "%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60); else snprintf(out, size, "%d:%02d", t / 60, t % 60); }
static int bar_x0, bar_x1, bar_y, vol_x0, vol_x1;
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int x, y, w, h; window_content_px(id, &x, &y, &w, &h);
    bool full = aurora_app_fullscreen(); appui_px_fill(x, y, w, h, 0x000000);
    int list_w = show_list && !full ? 260 : 0, vh = full ? h : h - BAR, vw = w - list_w;
    pthread_mutex_lock(&lock); double pos = position_locked(), dur = duration; bool p = paused, audio_only = !has_video && has_audio; pthread_mutex_unlock(&lock);
    if (shown.px && shown.w > 0) {
        long dw = vw, dh = (long)shown.h * vw / shown.w; if (dh > vh) { dh = vh; dw = (long)shown.w * vh / shown.h; }
        ui_image(x + (int)(vw - dw) / 2, y + (int)(vh - dh) / 2, (int)dw, (int)dh, shown.px, shown.w, shown.h, shown.w, false);
    } else {
        const char* base = list_index >= 0 ? strrchr(playlist[list_index], '/') : NULL;
        ui_icon(ICON_MUSIC, x + vw / 2 - 48, y + vh / 2 - 90, 96);
        appui_px_text_c(x + vw / 2, y + vh / 2 + 20, error_text[0] ? error_text : base ? base + 1 : "Open audio or video files from Files.", APPUI_F_BODY, error_text[0] ? APPUI_RED : APPUI_TEXT);
        if (audio_only && info[0]) appui_px_text_c(x + vw / 2, y + vh / 2 + 44, info, APPUI_F_SMALL, APPUI_SUBTLE);
    }
    if (list_w) {
        appui_px_fill(x + vw, y, list_w, vh, APPUI_SIDEBAR); appui_px_text(x + vw + 12, y + 10, "Playlist", APPUI_F_BOLD, APPUI_TEXT);
        for (int i = 0; i < list_count && 40 + i * 24 < vh; i++) { const char* s = strrchr(playlist[i], '/'); appui_px_row(x + vw + 6, y + 36 + i * 24, list_w - 12, 22, i == list_index); appui_px_text(x + vw + 14, y + 39 + i * 24, s ? s + 1 : playlist[i], APPUI_F_SMALL, APPUI_TEXT); }
    }
    if (full) return;
    int by = y + h - BAR; appui_px_fill(x, by, w, BAR, APPUI_SIDEBAR);
    appui_px_button(x + 10, by + 12, 40, 30, "<<", false); appui_px_button(x + 54, by + 12, 56, 30, p ? "Play" : "Pause", true); appui_px_button(x + 114, by + 12, 40, 30, ">>", false);
    char now_text[32], total[32]; time_text(now_text, sizeof(now_text), pos); time_text(total, sizeof(total), dur);
    appui_px_text(x + 164, by + 19, now_text, APPUI_F_SMALL, APPUI_TEXT);
    bar_x0 = x + 214; bar_x1 = x + w - 290; bar_y = by + 27; if (bar_x1 < bar_x0 + 40) bar_x1 = bar_x0 + 40;
    appui_px_card(bar_x0, bar_y - 2, bar_x1 - bar_x0, 5, 2, 0x4a4a50);
    if (dur > 0) { int fill = (int)((bar_x1 - bar_x0) * (pos / dur)); if (fill > bar_x1 - bar_x0) fill = bar_x1 - bar_x0; if (fill > 0) appui_px_card(bar_x0, bar_y - 2, fill, 5, 2, APPUI_ACCENT); ui_circle(bar_x0 + (fill > 0 ? fill : 0), bar_y, 6, 0xffffff, 255); }
    appui_px_text(bar_x1 + 10, by + 19, total, APPUI_F_SMALL, APPUI_SUBTLE);
    vol_x0 = x + w - 200; vol_x1 = x + w - 110; appui_px_text(vol_x0 - 30, by + 19, muted ? "Mute" : "Vol", APPUI_F_SMALL, APPUI_SUBTLE);
    appui_px_card(vol_x0, bar_y - 2, vol_x1 - vol_x0, 5, 2, 0x4a4a50); appui_px_card(vol_x0, bar_y - 2, (vol_x1 - vol_x0) * volume / 100, 5, 2, APPUI_TEXT);
    appui_px_button(x + w - 100, by + 12, 44, 30, "List", false); appui_px_button(x + w - 52, by + 12, 44, 30, "Full", false);
}
static double last_click; static int last_click_x, last_click_y;
static void click(int id, int px, int py) {
    int x, y, w, h; window_content_px(id, &x, &y, &w, &h); px += x; py += y; double t = now_s();
    bool dbl = t - last_click < 0.4 && abs(px - last_click_x) < 8 && abs(py - last_click_y) < 8; last_click = t; last_click_x = px; last_click_y = py;
    if (aurora_app_fullscreen()) { if (dbl) fullscreen(); return; }
    int by = y + h - BAR;
    if (py < by) {
        int list_w = show_list ? 260 : 0;
        if (list_w && px >= x + w - list_w) { int i = (py - y - 36) / 24; if (i >= 0 && i < list_count) start(i); return; }
        if (dbl) fullscreen(); else toggle_pause(); return;
    }
    if (px >= x + 10 && px < x + 50) { if (list_index > 0) start(list_index - 1); else seek(0); }
    else if (px >= x + 54 && px < x + 110) toggle_pause();
    else if (px >= x + 114 && px < x + 154) { if (list_index + 1 < list_count) start(list_index + 1); }
    else if (px >= bar_x0 - 6 && px <= bar_x1 + 6 && duration > 0) { double f = (double)(px - bar_x0) / (bar_x1 - bar_x0); seek(f < 0 ? 0 : f > 1 ? duration : f * duration); }
    else if (px >= vol_x0 - 4 && px <= vol_x1 + 4) { volume_drag = 1; set_volume((px - vol_x0) * 100 / (vol_x1 - vol_x0)); }
    else if (px >= x + w - 100 && px < x + w - 56) show_list = !show_list;
    else if (px >= x + w - 52 && px < x + w - 8) fullscreen();
}
static void scroll(int dir) { set_volume(volume - dir * 2); }
static void legacy_key(int id, char k) { (void)id; (void)k; }
static int probe(const char* path) {
    struct media m; char why[200];
    if (!open_media(path, &m, why, sizeof(why))) { printf("[64] AURORA PLAYER PROBE ok=0 path=%s why=%s\n", path, why); return 1; }
    printf("[64] AURORA PLAYER PROBE ok=1 path=%s format=%s duration=%.2f video=%s %dx%d audio=%s %dHz\n", path, m.fmt->iformat->name, m.fmt->duration != AV_NOPTS_VALUE ? m.fmt->duration / (double)AV_TIME_BASE : 0,
           m.video ? ff.avcodec_get_name(m.video->codec_id) : "-", m.video ? m.video->width : 0, m.video ? m.video->height : 0, m.audio ? ff.avcodec_get_name(m.audio->codec_id) : "-", m.audio ? m.audio->sample_rate : 0);
    close_media(&m); return 0;
}
int aurora_player_probe(const char* path) { return probe(path); }
int aurora_player_open(int argc, char** argv) {
    for (int i = 0; i < argc; i++) add_path(argv[i]);
    if (pipe2(wake, O_CLOEXEC | O_NONBLOCK)) wake[0] = wake[1] = -1; else aurora_app_set_wake_fd(wake[0]);
    aurora_app_set_key_hook(key_hook); aurora_app_set_tick(tick); aurora_app_set_scroll(scroll);
    int id = window_create("Media Player", 0, 0, 110, 40, draw, legacy_key); if (id < 0) return id;
    window_set_on_click(id, click);
    if (!ff_load()) { snprintf(error_text, sizeof(error_text), "%s", ff.why); printf("[64] AURORA PLAYER ERROR path=- why=%s\n", ff.why); fflush(stdout); }
    else if (list_count) start(0);
    return id;
}
