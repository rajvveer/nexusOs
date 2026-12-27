/* Media Player (aurora-app player [FILE|FOLDER ...]): films and music through Debian's FFmpeg 7.1 libraries (loaded at run
 * time with the headers of out/media-sdk; media_install.py --groups player, or the ffmpeg package) and ALSA (libasound.so.2:
 * the kernel mixer, so the volume per application of System Settings applies too). A decoding thread demuxes, decodes and
 * writes the sound, whose position is the clock; pictures, already scaled to the size they are shown at, go through a small
 * queue to the window, which shows the one due now. Without sound (or a sound card) the clock is the wall clock.
 * Keys: Space play/pause, Left/Right -/+ 5 s (Shift: 30 s), Up/Down volume, M mute, F (or a double click) full screen,
 * N/P next/previous, L the list, Esc leaves full screen. The list is the arguments (folders add their media files, sorted);
 * without arguments it is what Music, Videos and Downloads hold. The next item starts when one ends.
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
#include "aurora_apps.h"
#include "aurora_filekit.h"
#include "aurora_host.h"
#include "aurora_launch.h"
#include "aurora_ui.h"
#include "../../kernel/macui.h"
#include "../../kernel/window.h"

/* ---------------------------------------------------------------- the libraries */
#define FF_FUNCS(X) \
    X(avformat_open_input) X(avformat_find_stream_info) X(av_find_best_stream) X(av_read_frame) X(avformat_seek_file) X(avformat_close_input) \
    X(avcodec_find_decoder) X(avcodec_alloc_context3) X(avcodec_parameters_to_context) X(avcodec_open2) X(avcodec_send_packet) \
    X(avcodec_receive_frame) X(avcodec_flush_buffers) X(avcodec_free_context) X(av_packet_alloc) X(av_packet_free) X(av_packet_unref) \
    X(avcodec_get_name) X(av_dict_get) X(av_frame_alloc) X(av_frame_free) X(av_frame_unref) X(av_log_set_level) X(av_channel_layout_default) \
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
    for (int i = 0; i < 5; i++) if (!(handles[i] = dlopen(libs[i], RTLD_NOW | RTLD_GLOBAL))) { snprintf(ff.why, sizeof(ff.why), "%s is not installed", libs[i]); return false; }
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
#define MAX_W 1920
#define MAX_H 1200
#define QUEUE 8

/* ---------------------------------------------------------------- shared state (decoder thread <-> window) */
struct picture { double pts; int w, h; uint32_t* px; };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static struct picture queue[QUEUE]; static int q_head, q_count;
static struct picture shown, cover; static bool cover_new; static int show_w = 1280, show_h = 720;   /* show_*: physical pixels the window has for the picture */
static bool running, stop, paused, eof, has_audio, has_video, sound_ok, playing_any; static double seek_to = -1;
static double clock_pts, clock_at; static bool clock_valid;   /* the position clock_pts was at monotonic time clock_at */
static double duration, audio_end; static int volume = 80; static bool muted;
static unsigned long frames_shown, frames_dropped; static int wake[2] = {-1, -1};
static pthread_t thread; static char info[256], error_text[256], song[200], artist[200];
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
    if (m->vi >= 0 && (m->fmt->streams[m->vi]->disposition & AV_DISPOSITION_ATTACHED_PIC)) m->vi = -1;   /* cover art: load_cover() */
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
    if (f->sample_aspect_ratio.num > 0 && f->sample_aspect_ratio.den > 0) { long wide = (long)w * f->sample_aspect_ratio.num / f->sample_aspect_ratio.den; if (wide > 0 && wide < 16384) w = (int)wide; }
    pthread_mutex_lock(&lock); long most_w = show_w < MAX_W ? show_w : MAX_W, most_h = show_h < MAX_H ? show_h : MAX_H; pthread_mutex_unlock(&lock);   /* the size it is shown at, so the window only copies */
    if ((long)w * most_h > (long)h * most_w) { h = (int)((long)h * most_w / w); w = (int)most_w; } else { w = (int)((long)w * most_h / h); h = (int)most_h; }
    w &= ~1; h &= ~1; if (w < 2) w = 2; if (h < 2) h = 2;
    m->sws = ff.sws_getCachedContext(m->sws, f->width, f->height, (enum AVPixelFormat)f->format, w, h, AV_PIX_FMT_BGRA, SWS_BILINEAR, NULL, NULL, NULL);
    if (!m->sws) return;
    pthread_mutex_lock(&lock);
    while (q_count == QUEUE && !stop && seek_to < 0) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); t.tv_nsec += 20000000; if (t.tv_nsec >= 1000000000) { t.tv_sec++; t.tv_nsec -= 1000000000; } pthread_cond_timedwait(&changed, &lock, &t); }
    if (stop || seek_to >= 0) { pthread_mutex_unlock(&lock); return; }
    struct picture* slot = &queue[(q_head + q_count) % QUEUE]; pthread_mutex_unlock(&lock);
    if (!slot->px || slot->w != w || slot->h != h) { free(slot->px); slot->px = malloc((size_t)(w + 16) * h * 4); slot->w = w; slot->h = h; if (!slot->px) return; }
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
/* The picture a song carries, at most 512 pixels wide, and its name. */
static void load_cover(struct media* m) {
    static const char* const keys[] = {"title", "artist"}; char text[2][200] = {"", ""};
    for (int k = 0; k < 2; k++) { const AVDictionaryEntry* e = ff.av_dict_get(m->fmt->metadata, keys[k], NULL, 0); if (!e && m->ai >= 0) e = ff.av_dict_get(m->fmt->streams[m->ai]->metadata, keys[k], NULL, 0); if (e) snprintf(text[k], sizeof(text[k]), "%s", e->value); }
    pthread_mutex_lock(&lock); memcpy(song, text[0], sizeof(song)); memcpy(artist, text[1], sizeof(artist)); pthread_mutex_unlock(&lock);
    for (unsigned i = 0; i < m->fmt->nb_streams && m->vi < 0; i++) {
        AVStream* s = m->fmt->streams[i]; if (!(s->disposition & AV_DISPOSITION_ATTACHED_PIC) || !s->attached_pic.data) continue;
        AVCodecContext* c = open_codec(m->fmt, (int)i); AVFrame* f = c ? ff.av_frame_alloc() : NULL;
        if (f && ff.avcodec_send_packet(c, &s->attached_pic) >= 0) { ff.avcodec_send_packet(c, NULL);
            if (ff.avcodec_receive_frame(c, f) >= 0 && f->width > 0 && f->height > 0) {
                int side = f->width > f->height ? f->width : f->height, w = f->width, h = f->height; if (side > 512) { w = w * 512 / side; h = h * 512 / side; } if (w < 2) w = 2; if (h < 2) h = 2;
                uint32_t* px = malloc((size_t)(w + 16) * h * 4); struct SwsContext* sws = px ? ff.sws_getCachedContext(NULL, f->width, f->height, (enum AVPixelFormat)f->format, w, h, AV_PIX_FMT_BGRA, SWS_BILINEAR, NULL, NULL, NULL) : NULL;
                if (sws) { uint8_t* dst[4] = {(uint8_t*)px, NULL, NULL, NULL}; int stride[4] = {w * 4, 0, 0, 0}; ff.sws_scale(sws, (const uint8_t* const*)f->data, f->linesize, 0, f->height, dst, stride); ff.sws_freeContext(sws);
                    pthread_mutex_lock(&lock); free(cover.px); cover = (struct picture){0, w, h, px}; cover_new = true; pthread_mutex_unlock(&lock); } else free(px);
            } }
        if (f) ff.av_frame_free(&f); if (c) ff.avcodec_free_context(&c); break;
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
    fflush(stdout); load_cover(&m); poke();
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

/* ---------------------------------------------------------------- the list and control */
#define LIST 512
enum { PLAY = 1, PREV, NEXT, SEEK, VOLUME, MUTE, SHOW_LIST, FULL, ITEM, STAGE, BAR, GET, SOUND };
static char* playlist[LIST]; static int list_count, list_index = -1; static bool show_list; static struct ui_scroll scroll;
static int win_w, win_h, seek_x, seek_w, volume_x, stage_w; static double last_report, scrub = -1, scrub_at; static uint64_t moved_at; static bool awake_now;
static struct app_hooks player_hooks;
static const char* leaf(const char* path) { const char* s = strrchr(path, '/'); return s ? s + 1 : path; }
static bool media_name(const char* name) { enum file_kind k = file_kind(name, 0100644); return k == KIND_AUDIO || k == KIND_VIDEO; }
static int by_name(const void* a, const void* b) { return file_order(leaf(*(char* const*)a), leaf(*(char* const*)b)); }
static void add_path(const char* path, int depth) {
    char real[PATH_MAX]; struct stat st; if (!realpath(path, real) || stat(real, &st)) { if (!depth) printf("[64] AURORA PLAYER ERROR path=%s why=%s\n", path, strerror(errno)); return; }
    if (!S_ISDIR(st.st_mode)) { if (list_count < LIST) playlist[list_count++] = strdup(real); return; }
    DIR* d = opendir(real); if (!d) return; int first = list_count; struct dirent* e;
    while ((e = readdir(d)) && list_count < LIST) { char full[PATH_MAX]; if (e->d_name[0] == '.' || snprintf(full, sizeof(full), "%s/%s", real, e->d_name) >= (int)sizeof(full)) continue;
        if (e->d_type == DT_DIR && depth < 3) add_path(full, depth + 1); else if (e->d_type != DT_DIR && media_name(e->d_name)) playlist[list_count++] = strdup(full); }
    closedir(d); qsort(playlist + first, (size_t)(list_count - first), sizeof(*playlist), by_name);
}
static void stop_playback(void) {
    pthread_mutex_lock(&lock); stop = true; pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock);
    if (thread) { pthread_join(thread, NULL); thread = 0; }
    pthread_mutex_lock(&lock); stop = false; running = false; q_head = q_count = 0; paused = false; eof = false; seek_to = -1; clock_valid = false; clock_pts = 0; audio_end = 0; duration = 0; playing_any = false; pthread_mutex_unlock(&lock);
}
static void start(int index) {
    stop_playback(); if (index < 0 || index >= list_count) return;
    list_index = index; snprintf(current_path, sizeof(current_path), "%s", playlist[index]); error_text[0] = info[0] = song[0] = artist[0] = 0; frames_shown = frames_dropped = 0; scrub = -1;
    free(shown.px); free(cover.px); memset(&shown, 0, sizeof(shown)); memset(&cover, 0, sizeof(cover)); has_audio = has_video = false; moved_at = app_ms();
    char t[300]; snprintf(t, sizeof(t), "%.200s - Media Player", leaf(current_path)); app_title(t); ui_scroll_show(&scroll, index * 46, index * 46 + 46);
    running = true; if (pthread_create(&thread, NULL, decoder, NULL)) { running = false; thread = 0; snprintf(error_text, sizeof(error_text), "The decoder cannot start"); }
    printf("[64] AURORA PLAYER PLAYING index=%d of %d path=%s\n", index + 1, list_count, current_path); fflush(stdout);
}
static void toggle_pause(void) {
    if (!thread) { if (list_count) start(list_index < 0 ? 0 : list_index); return; }   /* ended: once more */
    pthread_mutex_lock(&lock);
    if (!paused) { clock_pts = position_locked(); clock_at = now_s(); paused = true; } else { clock_at = now_s(); paused = false; if (has_audio && sound_ok) clock_valid = false; }
    bool p = paused; double at = clock_pts; pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock);
    printf("[64] AURORA PLAYER %s at=%.2f\n", p ? "PAUSED" : "RESUMED", at); fflush(stdout);
}
static void seek(double to) {
    if (!thread) return;
    pthread_mutex_lock(&lock); if (duration > 0 && to > duration - 0.5) to = duration - 0.5; if (to < 0) to = 0;
    seek_to = to; clock_pts = to; clock_at = now_s(); pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock);
}
static void step(int by) { int to = list_index + by; if (by < 0) { pthread_mutex_lock(&lock); double at = position_locked(); pthread_mutex_unlock(&lock); if (at > 4 || to < 0) { seek(0); return; } } if (to >= 0 && to < list_count) start(to); }
static void set_volume(int v) { pthread_mutex_lock(&lock); volume = v < 0 ? 0 : v > 100 ? 100 : v; muted = false; v = volume; pthread_mutex_unlock(&lock); printf("[64] AURORA PLAYER VOLUME percent=%d\n", v); fflush(stdout); }
static void toggle_mute(void) { pthread_mutex_lock(&lock); muted = !muted; bool m = muted; pthread_mutex_unlock(&lock); printf("[64] AURORA PLAYER MUTE %s\n", m ? "on" : "off"); fflush(stdout); }
static void fullscreen(void) { bool on = !app_fullscreen(); app_set_fullscreen(on); moved_at = app_ms(); printf("[64] AURORA PLAYER FULLSCREEN %s\n", on ? "on" : "off"); fflush(stdout); }
/* The controls leave a playing film after a while without the pointer. */
static bool controls(void) { return !shown.px || paused || !thread || scrub >= 0 || app_ms() - moved_at < 2600; }

static bool tick(void) {
    char poked[64]; while (wake[0] >= 0 && read(wake[0], poked, sizeof(poked)) > 0) {}
    static int lx, ly; static bool were = true; int px, py; app_pointer(&px, &py); if (px != lx || py != ly) { lx = px; ly = py; moved_at = app_ms(); }
    bool redraw = false, on = controls(); if (on != were) { were = on; redraw = true; } app_chrome(on);
    player_hooks.tick_ms = 250; if (list_index < 0 || !thread) { if (awake_now) app_keep_awake(awake_now = false); return redraw; }
    pthread_mutex_lock(&lock); double pos = position_locked();
    if (!clock_valid && has_video && (!has_audio || !sound_ok) && q_count) { clock_pts = queue[q_head].pts; clock_at = now_s(); clock_valid = true; pos = clock_pts; }
    if (!paused || !shown.px) {
        while (q_count >= 2 && queue[(q_head + 1) % QUEUE].pts <= pos) { q_head = (q_head + 1) % QUEUE; q_count--; frames_dropped++; }
        if (q_count && queue[q_head].pts <= pos + 0.004 && (clock_valid || !has_audio)) {
            struct picture* p = &queue[q_head]; struct picture t = shown; shown = *p; *p = t; q_head = (q_head + 1) % QUEUE; q_count--; frames_shown++; redraw = true;
            pthread_cond_broadcast(&changed);
        }
    }
    if (q_count && !paused) { double wait = (queue[q_head].pts - pos) * 1000; player_hooks.tick_ms = wait < 1 ? 1 : wait > 250 ? 250 : (int)wait; }
    if (cover_new) { cover_new = false; redraw = true; }
    bool done = !running || (eof && !q_count && (!has_audio || !sound_ok || pos >= audio_end - 0.05)), alive = running, awake = running && !paused && has_video; pthread_mutex_unlock(&lock);
    if (awake != awake_now) app_keep_awake(awake_now = awake);
    double t = now_s(); if (t - last_report >= 1) { last_report = t; if (alive && !paused) { printf("[64] AURORA PLAYER POSITION t=%.2f frames=%lu dropped=%lu\n", pos, frames_shown, frames_dropped); fflush(stdout); } redraw = true; }
    if (done) {
        stop_playback();   /* the decoder waits at the end for a seek: stop it, then join */
        if (error_text[0]) { printf("[64] AURORA PLAYER ERROR path=%s why=%s\n", current_path, error_text); fflush(stdout); }
        printf("[64] AURORA PLAYER ENDED index=%d frames=%lu\n", list_index + 1, frames_shown); fflush(stdout);
        if (!error_text[0] && list_index + 1 < list_count) start(list_index + 1);
        redraw = true;
    }
    return redraw;
}

/* ---------------------------------------------------------------- the window */
static void time_text(char* out, size_t size, double s) { if (s < 0) s = 0; int t = (int)s; if (t >= 3600) snprintf(out, size, "%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60); else snprintf(out, size, "%d:%02d", t / 60, t % 60); }
static void draw_controls(int cx, int bottom, int room, double pos, double total, bool p) {
    int w = room - 32 < 620 ? room - 32 : 620, h = 88, x = cx - w / 2, y = bottom - h; char text[32]; bool wide = w > 400;
    ui_tint(x, y, w, h, 18, 0x202126, 236); ui_stroke(x, y, w, h, 18, 34);
    ui_icon_button(UI_ID(MUTE, 0), x + 12, y + 10, 34, muted || !volume ? G_MUTE : G_VOLUME, 0, muted ? "Sound on (M)" : "Mute (M)"); volume_x = x + 50; if (wide) ui_slider(UI_ID(VOLUME, 0), volume_x, y + 17, 84, muted ? 0 : volume * 10);
    ui_icon_button(UI_ID(PREV, 0), cx - 64, y + 10, 34, G_PREV, 0, "Previous (P)"); ui_hot(UI_ID(PLAY, 0), cx - 21, y + 6, 42, 42); ui_tip(p ? "Play (Space)" : "Pause (Space)"); ui_note_button(cx - 21, y + 6, 42, 42, p ? "Play" : "Pause");
    ui_dot(cx, y + 27, 21, ui_over(UI_ID(PLAY, 0)) ? 0xFFFFFF : 0xE9EAEE); ui_glyph(p ? G_PLAY : G_PAUSE, cx - 10 + (p ? 1 : 0), y + 17, 20, 0x17181B);
    ui_icon_button(UI_ID(NEXT, 0), cx + 30, y + 10, 34, G_NEXT, list_index + 1 < list_count ? 0 : UI_OFF, "Next (N)");
    ui_icon_button(UI_ID(FULL, 0), x + w - 46, y + 10, 34, G_FULLSCREEN, app_fullscreen() ? UI_ON : 0, app_fullscreen() ? "Leave full screen (Esc)" : "Full screen (F)"); if (!app_fullscreen()) ui_icon_button(UI_ID(SHOW_LIST, 0), x + w - 82, y + 10, 34, G_LIST, show_list ? UI_ON : 0, "List (L)");
    int side = total >= 3600 ? 66 : 52; time_text(text, sizeof(text), pos); ui_txt(x + 16, y + 68, text, 12, 0, UI_SUB); time_text(text, sizeof(text), total); ui_txt_r(x + w - 16, y + 68, text, 12, 0, UI_SUB);
    seek_x = x + 10 + side; seek_w = w - 20 - 2 * side; ui_slider(UI_ID(SEEK, 0), seek_x, y + 58, seek_w, total > 0 ? (int)(pos / total * 1000) : 0);
}
static void draw_list(int x, int w, int h) {
    char text[40]; ui_fill(x, 0, w, h, UI_SIDE); ui_vhair(x, 0, h); ui_txt(x + 18, 27, "List", 15, 1, UI_TEXT); snprintf(text, sizeof(text), list_count == 1 ? "%d title" : "%d titles", list_count); ui_txt_r(x + w - 18, 27, text, 12, 0, UI_FAINT); ui_hair(x, UI_HEADER - 1, w);
    int top = UI_HEADER, vh = h - top; ui_scroll_range(&scroll, vh, list_count * 46 + 12); ui_clip(x, top, w, vh);
    for (int i = (int)scroll.pos / 46; i < list_count; i++) {
        int y = top + 6 + i * 46 - (int)scroll.pos; if (y > h) break; if (y + 46 < top) continue; const char* name = leaf(playlist[i]); char shown_name[256]; snprintf(shown_name, sizeof(shown_name), "%s", name); char* dot = strrchr(shown_name, '.'); if (dot && dot != shown_name) *dot = 0;
        ui_row(UI_ID(ITEM, i), x + 8, y, w - 16, 44, i == list_index); file_icon(file_kind(name, 0100644), name, x + 16, y + 8, 28);
        ui_txt_fit(x + 54, y + 22, w - 54 - (i == list_index ? 44 : 20), shown_name, 13, i == list_index, UI_TEXT); if (i == list_index && thread) ui_glyph(paused ? G_PAUSE : G_VOLUME, x + w - 38, y + 14, 16, ui_accent);
    }
    ui_unclip(); ui_scrollbar(UI_ID(BAR, 0), x + w - 9, top, vh, &scroll);
}
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; window_content_px(id, NULL, NULL, &win_w, &win_h); int w = win_w, h = win_h; bool full = app_fullscreen(); int side = show_list && !full && w > 560 ? 270 : 0; stage_w = w - side;
    pthread_mutex_lock(&lock); double pos = scrub >= 0 ? scrub : position_locked(), total = duration; bool p = paused || !thread; char name[200], by[200], what[256]; memcpy(name, song, sizeof(name)); memcpy(by, artist, sizeof(by)); memcpy(what, info, sizeof(what)); struct picture art = cover;
    show_w = stage_w * ui_phys_scale() / 120; show_h = h * ui_phys_scale() / 120; if (show_w < 64) show_w = 64; if (show_h < 64) show_h = 64; pthread_mutex_unlock(&lock); if (total > 0 && pos > total) pos = total;
    int cx = stage_w / 2, cy = h / 2; bool film = shown.px != NULL, on = controls(); ui_fill(0, 0, stage_w, h, film ? 0 : UI_BG); ui_hot(UI_ID(STAGE, 0), 0, on ? UI_HEADER : 0, stage_w, h - (on ? UI_HEADER : 0));
    if (film) {
        long dw = stage_w, dh = (long)shown.h * stage_w / shown.w; if (dh > h) { dh = h; dw = (long)shown.w * h / shown.h; }
        ui_image((int)(stage_w - dw) / 2, (int)(h - dh) / 2, (int)dw, (int)dh, shown.px, shown.w, shown.h, shown.w, false);
    } else if (!ff.ok) {
        ui_empty(cx, cy - 50, G_VIDEO, "One more piece is needed", "Films and music are played with FFmpeg, which is not on this computer yet."); int bw = ui_button_w("Get FFmpeg", G_DOWNLOAD); ui_button(UI_ID(GET, 0), cx - bw / 2, cy + 40, bw, 32, "Get FFmpeg", G_DOWNLOAD, UI_PRIMARY);
    } else if (error_text[0]) ui_empty(cx, cy - 60, G_WARN, "This file cannot be played", error_text);
    else if (list_index < 0) ui_empty(cx, cy - 60, G_MUSIC, "Nothing to play yet", "Songs and films in Music, Videos and Downloads appear here.");
    else {   /* a song */
        int size = h < 460 ? 120 : h < 620 ? 180 : 240, x = cx - size / 2, y = cy - size / 2 - 70; if (y < UI_HEADER + 10) y = UI_HEADER + 10; char plain[200]; snprintf(plain, sizeof(plain), "%.199s", leaf(playlist[list_index])); char* dot = strrchr(plain, '.'); if (dot && dot != plain) *dot = 0;
        if (art.px) { int iw = art.w >= art.h ? size : size * art.w / art.h, ih = art.h >= art.w ? size : size * art.h / art.w; ui_image(cx - iw / 2, y + (size - ih) / 2, iw, ih, art.px, art.w, art.h, art.w, false); ui_stroke(cx - iw / 2, y + (size - ih) / 2, iw, ih, 2, 30); }
        else { ui_grad(x, y, size, size, 22, 0xFF5B7F, 0x7A2BE8); ui_stroke(x, y, size, size, 22, 40); int g = size * 9 / 20; ui_glyph_a(G_MUSIC, cx - g / 2, y + size / 2 - g / 2, g, 0xFFFFFF, 235); }
        ui_txt_fit_c(cx, y + size + 30, stage_w - 40, name[0] ? name : plain, 18, 1, UI_TEXT); ui_txt_fit_c(cx, y + size + 54, stage_w - 40, by[0] ? by : what, 13, 0, UI_SUB);
    }
    if (side) draw_list(stage_w, side, h);
    if (!on) return;
    if (film) ui_tint(0, 0, stage_w, UI_HEADER, 0, 0x101114, 190); int tx = full ? 20 : UI_LIGHTS + 6; ui_txt_fit(tx, 26, stage_w - tx - 20, film ? leaf(playlist[list_index]) : "Media Player", 15, 1, UI_TEXT);
    if (ff.ok && list_index >= 0) draw_controls(cx, h - 18, stage_w, pos, total, p);
}
static void scrub_to(int x, int phase) {
    pthread_mutex_lock(&lock); double total = duration; pthread_mutex_unlock(&lock); if (total <= 0 || !thread) { scrub = -1; return; }
    scrub = ui_slider_at(seek_x, seek_w, x) / 1000.0 * total; double t = now_s(); if (phase == 2 || t - scrub_at > 0.15) { scrub_at = t; seek(scrub); } if (phase == 2) scrub = -1;
}
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), i = UI_INDEX(hit);
    switch (UI_KIND(hit)) {
    case PLAY: toggle_pause(); break; case PREV: step(-1); break; case NEXT: step(1); break; case MUTE: toggle_mute(); break; case FULL: fullscreen(); break; case SHOW_LIST: show_list = !show_list; break;
    case ITEM: if (i < list_count) start(i); break; case STAGE: if (app_clicks() == 2) { toggle_pause(); fullscreen(); } else if (list_index >= 0 && ff.ok) toggle_pause(); break;
    case GET: if (!app_start_aurora("software", "ffmpeg")) ui_toast("Software does not start"); break;
    default: break;
    }
}
static void drag(int x, int y, int phase) {
    static int what; if (!phase) what = UI_KIND(ui_at(x, y)); if (what == SEEK) scrub_to(x, phase); else if (what == BAR) ui_scroll_drag(&scroll, y, UI_HEADER, win_h - UI_HEADER, phase);
    else if (what == VOLUME) { int v = ui_slider_at(volume_x, 84, x) / 10; if (v != volume || muted) set_volume(v); }
    if (phase == 2) what = 0;
}
static void wheel(int x, int y, int dx, int dy) { (void)y; (void)dx; if (x >= stage_w) ui_scroll_by(&scroll, dy); else { moved_at = app_ms(); set_volume(volume - dy / 14); } }
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    (void)utf8; uint32_t low = sym >= XKB_KEY_A && sym <= XKB_KEY_Z ? sym + 32 : sym; if (mods & (APP_CTRL | APP_ALT | APP_SUPER)) return false;
    switch (low) {
    case XKB_KEY_space: case XKB_KEY_XF86AudioPlay: case XKB_KEY_XF86AudioPause: toggle_pause(); return true;
    case XKB_KEY_Left: case XKB_KEY_Right: { pthread_mutex_lock(&lock); double p = position_locked(); pthread_mutex_unlock(&lock); moved_at = app_ms(); seek(p + (sym == XKB_KEY_Left ? -1 : 1) * (mods & APP_SHIFT ? 30 : 5)); return true; }
    case XKB_KEY_Up: moved_at = app_ms(); set_volume(volume + 10); return true; case XKB_KEY_Down: moved_at = app_ms(); set_volume(volume - 10); return true;
    case XKB_KEY_Escape: if (!app_fullscreen()) return false; fullscreen(); return true; case XKB_KEY_f: case XKB_KEY_F11: fullscreen(); return true; case XKB_KEY_m: toggle_mute(); return true;
    case XKB_KEY_n: case XKB_KEY_XF86AudioNext: step(1); return true; case XKB_KEY_p: case XKB_KEY_XF86AudioPrev: step(-1); return true; case XKB_KEY_l: show_list = !show_list; return true;
    default: return false;
    }
}
static void cleanup(void) { stop_playback(); }
bool player_ready(void) { return ff_load(); }
int player_probe(const char* path) {
    struct media m; char why[200];
    if (!open_media(path, &m, why, sizeof(why))) { printf("[64] AURORA PLAYER PROBE ok=0 path=%s why=%s\n", path, why); return 1; }
    printf("[64] AURORA PLAYER PROBE ok=1 path=%s format=%s duration=%.2f video=%s %dx%d audio=%s %dHz\n", path, m.fmt->iformat->name, m.fmt->duration != AV_NOPTS_VALUE ? m.fmt->duration / (double)AV_TIME_BASE : 0,
           m.video ? ff.avcodec_get_name(m.video->codec_id) : "-", m.video ? m.video->width : 0, m.video ? m.video->height : 0, m.audio ? ff.avcodec_get_name(m.audio->codec_id) : "-", m.audio ? m.audio->sample_rate : 0);
    close_media(&m); return 0;
}
int player_app_open(int argc, char** argv) {
    int id = window_create("Media Player", 0, 0, 100, 38, draw, NULL); if (id < 0) return id;
    for (int i = 0; i < argc; i++) add_path(argv[i], 0);
    if (!argc) { static const char* const folders[] = {"Music", "Videos", "Downloads"}; char path[PATH_MAX]; for (int i = 0; i < 3; i++) { snprintf(path, sizeof(path), "%s/%s", file_home(), folders[i]); add_path(path, 1); } show_list = list_count > 1; }
    if (pipe2(wake, O_CLOEXEC | O_NONBLOCK)) wake[0] = wake[1] = -1; else app_watch(wake[0]);
    player_hooks = (struct app_hooks){.key = key, .wheel = wheel, .drag = drag, .tick = tick, .tick_ms = 30, .cleanup = cleanup}; app_size(960, 600, 420, 320); app_unified(UI_HEADER); app_hooks(&player_hooks); window_set_on_click(id, click); moved_at = app_ms();
    if (!ff_load()) { printf("[64] AURORA PLAYER ERROR path=- why=%s\n", ff.why); fflush(stdout); }
    else if (argc && list_count) start(0);
    else if (list_count) { list_index = 0; }
    return id;
}
