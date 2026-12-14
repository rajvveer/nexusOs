/* NexusOS games round (io): the sound APIs Windows games use, each playing a sine tone of a given frequency so that
 * tests/test_wine_io.py can find and judge it in QEMU's captured audio (frequency, duration, gaps, left/right).
 *
 *   wisound.exe TEST [args]            (x86_64-windows-gnu and x86-windows-gnu, zig cc; console program, no window)
 *     info                             default render endpoint: mix format, device periods
 *     waveout HZ SECONDS               waveOutOpen/Write with 50 ms headers (44100 Hz S16 stereo)
 *     dsstatic HZ SECONDS              DirectSound: one static buffer played once
 *     dsstream HZ SECONDS              DirectSound: 1 s looping buffer refilled ahead of the play cursor
 *     dsloop HZ SECONDS                DirectSound: 1 s buffer with DSBPLAY_LOOPING
 *     dsmulti N HZ STEP SECONDS        DirectSound: N looping buffers at HZ, HZ+STEP, ... at once
 *     ds3d HZ SECONDS                  DirectSound 3D: a mono source left of the listener, then right of it
 *     xa2 DLL HZ SECONDS               XAudio2 (DLL = xaudio2_9.dll, xaudio2_8.dll: XAudio2Create; xaudio2_7: COM)
 *     wasapi MODE HZ SECONDS           WASAPI MODE = event | poll (shared) | excl (exclusive, polled) | exclev (exclusive, event driven)
 *     burst API HZ COUNT               COUNT 60 ms tones on a running stream (API = dsound | xa2 | wasapi), a "WI MARK burst" line at each
 *     burn THREADS SECONDS             busy threads (keeps CPUs busy next to a player)
 * Every test prints WI PASS/FAIL lines for what the program itself can see (API results, positions, timing) and one
 * "WI INFO <test>: tone hz=.. start=.. end=.." line; the program exits with the number of failed checks. */
#include <initguid.h>
#include "wi_common.h"
#include <objbase.h>
#include <mmsystem.h>
#include <mmreg.h>
#include <dsound.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <xaudio2.h>

#define AMPLITUDE 0.2
struct tone { double phase, step, amplitude; };
static struct tone tone_make(double hz, double rate, double amplitude) { struct tone t = {0, 2 * WI_PI * hz / rate, amplitude}; return t; }
static double tone_next(struct tone* t) { double v = sin(t->phase) * t->amplitude; t->phase += t->step; if (t->phase > 2 * WI_PI) t->phase -= 2 * WI_PI; return v; }
static void tone_s16(struct tone* t, short* out, unsigned frames, unsigned channels) {
    for (unsigned i = 0; i < frames; i++) { short v = (short)lrint(tone_next(t) * 32767.0); for (unsigned c = 0; c < channels; c++) *out++ = v; }
}
static void tone_f32(struct tone* t, float* out, unsigned frames, unsigned channels) {
    for (unsigned i = 0; i < frames; i++) { float v = (float)tone_next(t); for (unsigned c = 0; c < channels; c++) *out++ = v; }
}
static WAVEFORMATEX pcm_format(unsigned rate, unsigned channels) {
    WAVEFORMATEX f = {0}; f.wFormatTag = WAVE_FORMAT_PCM; f.nChannels = (WORD)channels; f.nSamplesPerSec = rate; f.wBitsPerSample = 16;
    f.nBlockAlign = (WORD)(channels * 2); f.nAvgBytesPerSec = rate * f.nBlockAlign; return f;
}
static void tone_times(const char* test, double hz, double start, double end) { wi_info(test, "tone hz=%.0f start=%.3f end=%.3f seconds=%.3f", hz, start, end, end - start); }

/* ---------------------------------------------------------------- winmm */
static void test_waveout(double hz, double seconds) {
    const char* T = "waveout"; enum { HEADERS = 8, FRAMES = 2205 };
    static short data[HEADERS][FRAMES * 2]; WAVEHDR header[HEADERS]; memset(header, 0, sizeof(header));
    WAVEFORMATEX format = pcm_format(44100, 2); HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL); HWAVEOUT out = NULL;
    MMRESULT r = waveOutOpen(&out, WAVE_MAPPER, &format, (DWORD_PTR)event, 0, CALLBACK_EVENT);
    if (!wi_check(r == MMSYSERR_NOERROR, T, "waveOutOpen(WAVE_MAPPER, 44100 Hz S16 stereo) result=%u devices=%u", r, waveOutGetNumDevs())) return;
    for (int i = 0; i < HEADERS; i++) { header[i].lpData = (char*)data[i]; header[i].dwBufferLength = FRAMES * 4; waveOutPrepareHeader(out, &header[i], sizeof(WAVEHDR)); }
    struct tone t = tone_make(hz, 44100, AMPLITUDE); uint64_t total = (uint64_t)(seconds * 44100), written = 0; int stalled = 0, errors = 0;
    double start = wi_now();
    while (written < total && !stalled) {
        int queued = 0;
        for (int i = 0; i < HEADERS && written < total; i++) {
            if (header[i].dwFlags & WHDR_INQUEUE) continue;
            tone_s16(&t, data[i], FRAMES, 2);
            if (waveOutWrite(out, &header[i], sizeof(WAVEHDR)) != MMSYSERR_NOERROR) errors++;
            written += FRAMES; queued++;
        }
        if (!queued && WaitForSingleObject(event, 2000) != WAIT_OBJECT_0) stalled = 1;
    }
    double deadline = wi_now() + 5; int busy = 1;
    while (busy && wi_now() < deadline) { busy = 0; for (int i = 0; i < HEADERS; i++) if (header[i].dwFlags & WHDR_INQUEUE) busy = 1; if (busy) Sleep(5); }
    double end = wi_now(); MMTIME position; memset(&position, 0, sizeof(position)); position.wType = TIME_SAMPLES; waveOutGetPosition(out, &position, sizeof(position));
    tone_times(T, hz, start, end);
    wi_check(!stalled && !errors && !busy, T, "every header is played (WOM_DONE events; stalled=%d write errors=%d left=%d)", stalled, errors, busy);
    wi_check(position.wType == TIME_SAMPLES && position.u.sample + 4410 >= written && position.u.sample <= written, T,
             "waveOutGetPosition reaches the written frames (%lu of %llu)", (unsigned long)position.u.sample, (unsigned long long)written);
    double expect = (double)written / 44100;
    wi_check(end - start > expect - 0.35 && end - start < expect + 0.6, T, "%.2f s of audio is consumed in %.2f s (%.0f ms still queued below the API at the end)", expect, end - start, (expect - (end - start)) * 1000);
    waveOutReset(out); for (int i = 0; i < HEADERS; i++) waveOutUnprepareHeader(out, &header[i], sizeof(WAVEHDR));
    wi_check(waveOutClose(out) == MMSYSERR_NOERROR, T, "waveOutClose");
    CloseHandle(event);
}

/* ---------------------------------------------------------------- DirectSound */
static IDirectSound8* ds_open(const char* T) {
    IDirectSound8* ds = NULL; HRESULT hr = DirectSoundCreate8(NULL, &ds, NULL);
    if (!wi_check(SUCCEEDED(hr) && ds, T, "DirectSoundCreate8 (hr=0x%08lx)", (unsigned long)hr)) return NULL;
    hr = IDirectSound8_SetCooperativeLevel(ds, GetDesktopWindow(), DSSCL_PRIORITY);
    wi_check(SUCCEEDED(hr), T, "SetCooperativeLevel(DSSCL_PRIORITY) (hr=0x%08lx)", (unsigned long)hr);
    return ds;
}
static IDirectSoundBuffer* ds_buffer(IDirectSound8* ds, const char* T, unsigned rate, unsigned channels, unsigned frames, DWORD flags) {
    WAVEFORMATEX format = pcm_format(rate, channels); DSBUFFERDESC desc; memset(&desc, 0, sizeof(desc));
    desc.dwSize = sizeof(desc); desc.dwFlags = flags | DSBCAPS_GLOBALFOCUS | DSBCAPS_GETCURRENTPOSITION2; desc.dwBufferBytes = frames * format.nBlockAlign; desc.lpwfxFormat = &format;
    IDirectSoundBuffer* buffer = NULL; HRESULT hr = IDirectSound8_CreateSoundBuffer(ds, &desc, &buffer, NULL);
    if (!SUCCEEDED(hr) || !buffer) { wi_check(0, T, "CreateSoundBuffer %u Hz %u ch %u frames flags=0x%lx (hr=0x%08lx)", rate, channels, frames, (unsigned long)flags, (unsigned long)hr); return NULL; }
    return buffer;
}
/* Write frames of the tone at byte offset `at` (wrapping). */
static int ds_write(IDirectSoundBuffer* buffer, struct tone* t, DWORD at, unsigned frames, unsigned channels, int silence) {
    void *a = NULL, *b = NULL; DWORD an = 0, bn = 0; unsigned frame = channels * 2;
    HRESULT hr = IDirectSoundBuffer_Lock(buffer, at, frames * frame, &a, &an, &b, &bn, 0);
    if (hr == DSERR_BUFFERLOST) { IDirectSoundBuffer_Restore(buffer); hr = IDirectSoundBuffer_Lock(buffer, at, frames * frame, &a, &an, &b, &bn, 0); }
    if (FAILED(hr)) return 0;
    if (silence) { memset(a, 0, an); if (b) memset(b, 0, bn); }
    else { tone_s16(t, a, an / frame, channels); if (b) tone_s16(t, b, bn / frame, channels); }
    IDirectSoundBuffer_Unlock(buffer, a, an, b, bn); return 1;
}
static void test_dsstatic(double hz, double seconds) {
    const char* T = "dsstatic"; IDirectSound8* ds = ds_open(T); if (!ds) return;
    unsigned frames = (unsigned)(seconds * 44100); IDirectSoundBuffer* buffer = ds_buffer(ds, T, 44100, 2, frames, DSBCAPS_STATIC | DSBCAPS_CTRLVOLUME);
    if (buffer) {
        struct tone t = tone_make(hz, 44100, AMPLITUDE);
        wi_check(ds_write(buffer, &t, 0, frames, 2, 0), T, "Lock/Unlock fills the static buffer (%u frames)", frames);
        double start = wi_now(), first_move = -1; DWORD play = 0, last = 0, status = DSBSTATUS_PLAYING; int backwards = 0;
        HRESULT hr = IDirectSoundBuffer_Play(buffer, 0, 0, 0);
        wi_check(SUCCEEDED(hr), T, "Play (hr=0x%08lx)", (unsigned long)hr);
        while (wi_now() - start < seconds + 3) {
            IDirectSoundBuffer_GetStatus(buffer, &status); if (!(status & DSBSTATUS_PLAYING)) break;
            IDirectSoundBuffer_GetCurrentPosition(buffer, &play, NULL);
            if (play && first_move < 0) first_move = wi_now() - start;
            if (play < last) backwards++;
            last = play; Sleep(5);
        }
        double end = wi_now(); tone_times(T, hz, start, end);
        wi_check(!(status & DSBSTATUS_PLAYING), T, "the buffer stops by itself at its end (status=0x%lx)", (unsigned long)status);
        wi_check(!backwards && last > frames * 4 * 8 / 10, T, "the play cursor advances to the end (last=%lu of %u bytes, backwards=%d)", (unsigned long)last, frames * 4, backwards);
        wi_check(end - start > seconds - 0.35 && end - start < seconds + 0.5, T, "a %.2f s buffer plays for %.2f s (cursor first moved after %.0f ms)", seconds, end - start, first_move * 1000);
        IDirectSoundBuffer_Release(buffer);
    }
    IDirectSound8_Release(ds);
}
static void test_dsstream(double hz, double seconds) {
    const char* T = "dsstream"; IDirectSound8* ds = ds_open(T); if (!ds) return;
    enum { RATE = 44100, SIZE = RATE * 4, AHEAD = RATE / 5 * 4, CHUNK = RATE / 50 };   /* 1 s buffer, 200 ms ahead, 20 ms chunks */
    IDirectSoundBuffer* buffer = ds_buffer(ds, T, RATE, 2, RATE, DSBCAPS_CTRLVOLUME);
    if (buffer) {
        struct tone t = tone_make(hz, RATE, AMPLITUDE); uint64_t total = (uint64_t)(seconds * RATE), written = 0; DWORD next = 0, play = 0;
        int underruns = 0, errors = 0; unsigned min_ahead = SIZE, tail = RATE * 3 / 10;   /* 300 ms of silence after the tone */
        while (written * 4 < AHEAD) { if (!ds_write(buffer, &t, next, CHUNK, 2, 0)) errors++; next = (next + CHUNK * 4) % SIZE; written += CHUNK; }
        double start = wi_now(); HRESULT hr = IDirectSoundBuffer_Play(buffer, 0, 0, DSBPLAY_LOOPING);
        wi_check(SUCCEEDED(hr), T, "Play(DSBPLAY_LOOPING) (hr=0x%08lx)", (unsigned long)hr);
        double tone_end = 0; uint64_t tail_written = 0;
        for (;;) {
            IDirectSoundBuffer_GetCurrentPosition(buffer, &play, NULL);
            unsigned ahead = (next + SIZE - play) % SIZE;
            if (ahead > SIZE * 3 / 4) { underruns++; ahead = 0; next = play; }           /* the play cursor passed the data */
            if (ahead < min_ahead) min_ahead = ahead;
            while (ahead < AHEAD && (written < total || tail_written < tail)) {
                int silent = written >= total;
                if (!ds_write(buffer, &t, next, CHUNK, 2, silent)) errors++;
                next = (next + CHUNK * 4) % SIZE; ahead += CHUNK * 4;
                if (silent) tail_written += CHUNK; else written += CHUNK;
            }
            if (written >= total && tail_written >= tail) {
                if (!tone_end) tone_end = wi_now();
                if (ahead <= tail * 4 * 2 / 3) break;        /* the cursor is inside the silent tail */
            }
            if (wi_now() - start > seconds + 5) { errors++; break; }
            Sleep(10);
        }
        double end = wi_now(); IDirectSoundBuffer_Stop(buffer);
        tone_times(T, hz, start, end);
        wi_check(!errors, T, "streaming with Lock/Unlock ahead of the play cursor (errors=%d)", errors);
        wi_check(!underruns, T, "the play cursor never passes the written data (underruns=%d, least lead %u ms)", underruns, min_ahead / 4 * 1000 / RATE);
        wi_check(end - start > seconds - 0.35 && end - start < seconds + 0.8, T, "%.2f s of audio plays in %.2f s", seconds, end - start);
        IDirectSoundBuffer_Release(buffer);
    }
    IDirectSound8_Release(ds);
}
static void test_dsloop(double hz, double seconds) {
    const char* T = "dsloop"; IDirectSound8* ds = ds_open(T); if (!ds) return;
    IDirectSoundBuffer* buffer = ds_buffer(ds, T, 44100, 2, 44100, DSBCAPS_STATIC);
    if (buffer) {
        struct tone t = tone_make(floor(hz), 44100, AMPLITUDE); ds_write(buffer, &t, 0, 44100, 2, 0);
        double start = wi_now(); HRESULT hr = IDirectSoundBuffer_Play(buffer, 0, 0, DSBPLAY_LOOPING); DWORD play = 0, last = 0, status = 0; int wraps = 0;
        wi_check(SUCCEEDED(hr), T, "Play(DSBPLAY_LOOPING) (hr=0x%08lx)", (unsigned long)hr);
        while (wi_now() - start < seconds) { IDirectSoundBuffer_GetCurrentPosition(buffer, &play, NULL); if (play < last) wraps++; last = play; Sleep(5); }
        IDirectSoundBuffer_GetStatus(buffer, &status); hr = IDirectSoundBuffer_Stop(buffer); double end = wi_now();
        tone_times(T, hz, start, end);
        wi_check((status & (DSBSTATUS_PLAYING | DSBSTATUS_LOOPING)) == (DSBSTATUS_PLAYING | DSBSTATUS_LOOPING), T, "status is PLAYING|LOOPING while it loops (0x%lx)", (unsigned long)status);
        int expect = (int)seconds;
        wi_check(wraps >= expect - 1 && wraps <= expect + 1, T, "the play cursor wraps once per second (%d wraps in %.2f s)", wraps, end - start);
        IDirectSoundBuffer_GetStatus(buffer, &status);
        wi_check(SUCCEEDED(hr) && !(status & DSBSTATUS_PLAYING), T, "Stop ends the loop");
        IDirectSoundBuffer_Release(buffer);
    }
    IDirectSound8_Release(ds);
}
static void test_dsmulti(int count, double hz, double step, double seconds) {
    const char* T = "dsmulti"; IDirectSound8* ds = ds_open(T); if (!ds) return;
    enum { MAX = 32 }; IDirectSoundBuffer* buffer[MAX]; int made = 0, playing = 0, moving = 0;
    if (count > MAX) count = MAX;
    for (int i = 0; i < count; i++) {
        buffer[i] = ds_buffer(ds, T, 44100, 2, 44100, DSBCAPS_STATIC | DSBCAPS_CTRLVOLUME | DSBCAPS_CTRLPAN | DSBCAPS_CTRLFREQUENCY);
        if (!buffer[i]) continue;
        struct tone t = tone_make(floor(hz + i * step), 44100, AMPLITUDE * 2 / (count > 2 ? count : 2)); ds_write(buffer[i], &t, 0, 44100, 2, 0); made++;
    }
    wi_check(made == count, T, "%d of %d secondary buffers created", made, count);
    double start = wi_now();
    for (int i = 0; i < count; i++) if (buffer[i] && SUCCEEDED(IDirectSoundBuffer_Play(buffer[i], 0, 0, DSBPLAY_LOOPING))) playing++;
    while (wi_now() - start < seconds) Sleep(10);
    for (int i = 0; i < count; i++) { DWORD play = 0; if (buffer[i]) { IDirectSoundBuffer_GetCurrentPosition(buffer[i], &play, NULL); if (play) moving++; } }
    for (int i = 0; i < count; i++) if (buffer[i]) IDirectSoundBuffer_Stop(buffer[i]);
    double end = wi_now(); tone_times(T, hz, start, end);
    wi_info(T, "tones count=%d hz=%.0f step=%.0f amplitude=%.4f", count, hz, step, AMPLITUDE * 2 / (count > 2 ? count : 2));
    wi_check(playing == count && moving == count, T, "%d buffers play at once (%d started, %d cursors moving)", count, playing, moving);
    for (int i = 0; i < count; i++) if (buffer[i]) IDirectSoundBuffer_Release(buffer[i]);
    IDirectSound8_Release(ds);
}
static void test_ds3d(double hz, double seconds) {
    const char* T = "ds3d"; IDirectSound8* ds = ds_open(T); if (!ds) return;
    IDirectSoundBuffer* buffer = ds_buffer(ds, T, 44100, 1, 44100, DSBCAPS_STATIC | DSBCAPS_CTRL3D);
    if (buffer) {
        IDirectSound3DBuffer* source = NULL; HRESULT hr = IDirectSoundBuffer_QueryInterface(buffer, &IID_IDirectSound3DBuffer, (void**)&source);
        if (wi_check(SUCCEEDED(hr) && source, T, "IDirectSound3DBuffer from a DSBCAPS_CTRL3D buffer (hr=0x%08lx)", (unsigned long)hr)) {
            struct tone t = tone_make(floor(hz), 44100, AMPLITUDE * 2); ds_write(buffer, &t, 0, 44100, 1, 0);
            IDirectSound3DBuffer_SetMode(source, DS3DMODE_NORMAL, DS3D_IMMEDIATE); IDirectSound3DBuffer_SetMinDistance(source, 2.0f, DS3D_IMMEDIATE);
            hr = IDirectSound3DBuffer_SetPosition(source, -2.0f, 0.0f, 0.0f, DS3D_IMMEDIATE);
            double start = wi_now(); HRESULT played = IDirectSoundBuffer_Play(buffer, 0, 0, DSBPLAY_LOOPING);
            while (wi_now() - start < seconds / 2) Sleep(10);
            double middle = wi_now(); HRESULT moved = IDirectSound3DBuffer_SetPosition(source, 2.0f, 0.0f, 0.0f, DS3D_IMMEDIATE);
            while (wi_now() - start < seconds) Sleep(10);
            IDirectSoundBuffer_Stop(buffer); double end = wi_now(); tone_times(T, hz, start, end);
            wi_info(T, "sides left_until=%.3f right_from=%.3f", middle - start, middle - start);
            wi_check(SUCCEEDED(hr) && SUCCEEDED(played) && SUCCEEDED(moved), T, "SetPosition left, Play, SetPosition right (0x%08lx 0x%08lx 0x%08lx)",
                     (unsigned long)hr, (unsigned long)played, (unsigned long)moved);
            IDirectSound3DBuffer_Release(source);
        }
        IDirectSoundBuffer_Release(buffer);
    }
    IDirectSound8_Release(ds);
}

/* ---------------------------------------------------------------- XAudio2 */
DEFINE_GUID(CLSID_XAudio27, 0x5a508685, 0xa254, 0x4fba, 0x9b, 0x82, 0x9a, 0x24, 0xb0, 0x03, 0x06, 0xaf);
DEFINE_GUID(IID_IXAudio27, 0x8bcf1f58, 0x9fe7, 0x4583, 0x8a, 0xc6, 0xe2, 0xad, 0xc4, 0x65, 0xc8, 0xbb);
/* XAudio2 2.7 (DirectX SDK June 2010) differs from 2.8+: created through COM, IXAudio2 has three more methods before
   RegisterForCallbacks, CreateMasteringVoice takes a device index and GetState no flags. Called through the vtables. */
typedef HRESULT (WINAPI *xa27_initialize)(void*, UINT32, UINT32);
typedef HRESULT (WINAPI *xa27_create_master)(void*, void**, UINT32, UINT32, UINT32, UINT32, const void*);
typedef HRESULT (WINAPI *xa_create_source)(void*, void**, const WAVEFORMATEX*, UINT32, float, void*, const void*, const void*);
typedef HRESULT (WINAPI *xa_start)(void*, UINT32, UINT32);
typedef HRESULT (WINAPI *xa_submit)(void*, const XAUDIO2_BUFFER*, const void*);
typedef void (WINAPI *xa27_state)(void*, XAUDIO2_VOICE_STATE*);
typedef void (WINAPI *xa29_state)(void*, XAUDIO2_VOICE_STATE*, UINT32);
typedef void (WINAPI *xa_destroy)(void*);
typedef ULONG (WINAPI *xa_release)(void*);
#define VT(object, index, type) ((type)(*(void***)(object))[index])
static void test_xaudio2(const char* dll, double hz, double seconds) {
    char T[32]; snprintf(T, sizeof(T), "xa2-%.9s", dll); if (strchr(T, '.')) *strchr(T, '.') = 0;
    int old = !_stricmp(dll, "xaudio2_7") || !_stricmp(dll, "xaudio2_7.dll"); void *engine = NULL, *master = NULL, *voice = NULL; HRESULT hr;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (old) {
        hr = CoCreateInstance(&CLSID_XAudio27, NULL, CLSCTX_INPROC_SERVER, &IID_IXAudio27, &engine);
        if (!wi_check(SUCCEEDED(hr) && engine, T, "CoCreateInstance(CLSID_XAudio2 2.7) (hr=0x%08lx)", (unsigned long)hr)) return;
        hr = VT(engine, 5, xa27_initialize)(engine, 0, 1);
        if (!wi_check(SUCCEEDED(hr), T, "IXAudio2::Initialize (hr=0x%08lx)", (unsigned long)hr)) return;
        hr = VT(engine, 10, xa27_create_master)(engine, &master, 2, 44100, 0, 0, NULL);
    } else {
        HMODULE module = LoadLibraryA(dll);
        if (!wi_check(module != NULL, T, "LoadLibrary(%s) (error %lu)", dll, GetLastError())) return;
        HRESULT (WINAPI *create)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR) = (void*)GetProcAddress(module, "XAudio2Create");
        if (!wi_check(create != NULL, T, "%s exports XAudio2Create", dll)) return;
        hr = create((IXAudio2**)&engine, 0, XAUDIO2_DEFAULT_PROCESSOR);
        if (!wi_check(SUCCEEDED(hr) && engine, T, "XAudio2Create (hr=0x%08lx)", (unsigned long)hr)) return;
        hr = IXAudio2_CreateMasteringVoice((IXAudio2*)engine, (IXAudio2MasteringVoice**)&master, 2, 44100, 0, NULL, NULL, AudioCategory_GameEffects);
    }
    if (!wi_check(SUCCEEDED(hr) && master, T, "CreateMasteringVoice 44100 Hz stereo (hr=0x%08lx)", (unsigned long)hr)) return;
    WAVEFORMATEX format = pcm_format(44100, 2);
    hr = VT(engine, old ? 8 : 5, xa_create_source)(engine, &voice, &format, 0, 2.0f, NULL, NULL, NULL);
    if (!wi_check(SUCCEEDED(hr) && voice, T, "CreateSourceVoice (hr=0x%08lx)", (unsigned long)hr)) return;
    enum { CHUNK = 4410, RING = 6 }; static short data[RING][CHUNK * 2]; struct tone t = tone_make(hz, 44100, AMPLITUDE);
    uint64_t total = (uint64_t)(seconds * 44100), written = 0, submitted = 0, most = 0; int errors = 0, starved = 0; XAUDIO2_VOICE_STATE state; memset(&state, 0, sizeof(state));
    double start = wi_now(); hr = VT(voice, 19, xa_start)(voice, 0, 0);
    wi_check(SUCCEEDED(hr), T, "IXAudio2SourceVoice::Start (hr=0x%08lx)", (unsigned long)hr);
    while (wi_now() - start < seconds + 5) {
        if (old) VT(voice, 25, xa27_state)(voice, &state); else VT(voice, 25, xa29_state)(voice, &state, 0);
        if (state.SamplesPlayed > most) most = state.SamplesPlayed;     /* restarts at 0 once the END_OF_STREAM buffer is done */
        if (written >= total && !state.BuffersQueued) break;
        if (written < total && submitted && !state.BuffersQueued) starved++;
        while (written < total && state.BuffersQueued < 4) {
            XAUDIO2_BUFFER buffer; memset(&buffer, 0, sizeof(buffer)); short* block = data[submitted % RING];
            tone_s16(&t, block, CHUNK, 2); buffer.AudioBytes = CHUNK * 4; buffer.pAudioData = (const BYTE*)block;
            written += CHUNK; if (written >= total) buffer.Flags = XAUDIO2_END_OF_STREAM;
            if (FAILED(VT(voice, 21, xa_submit)(voice, &buffer, NULL))) errors++;
            submitted++; state.BuffersQueued++;
        }
        Sleep(10);
    }
    double end = wi_now(); tone_times(T, hz, start, end);
    wi_check(!errors && !state.BuffersQueued, T, "%llu buffers of 100 ms submitted and played (errors=%d queued=%u)", (unsigned long long)submitted, errors, state.BuffersQueued);
    wi_check(!starved, T, "the voice never ran dry while the program kept 400 ms queued (starved=%d)", starved);
    wi_check(most + 4410 >= written && most <= written, T, "SamplesPlayed reaches the submitted frames (%llu of %llu)", (unsigned long long)most, (unsigned long long)written);
    double expect = (double)written / 44100;
    wi_check(end - start > expect - 0.35 && end - start < expect + 0.6, T, "%.2f s of audio is consumed in %.2f s (%.0f ms still queued below the API at the end)", expect, end - start, (expect - (end - start)) * 1000);
    VT(voice, 18, xa_destroy)(voice); VT(master, 18, xa_destroy)(master); VT(engine, 2, xa_release)(engine);
}

/* ---------------------------------------------------------------- WASAPI */
static IAudioClient* wasapi_client(const char* T) {
    IMMDeviceEnumerator* enumerator = NULL; IMMDevice* device = NULL; IAudioClient* client = NULL;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    HRESULT hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void**)&enumerator);
    if (!wi_check(SUCCEEDED(hr) && enumerator, T, "MMDeviceEnumerator (hr=0x%08lx)", (unsigned long)hr)) return NULL;
    hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(enumerator, eRender, eConsole, &device);
    if (wi_check(SUCCEEDED(hr) && device, T, "default render endpoint (hr=0x%08lx)", (unsigned long)hr)) {
        hr = IMMDevice_Activate(device, &IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&client);
        wi_check(SUCCEEDED(hr) && client, T, "IMMDevice::Activate(IAudioClient) (hr=0x%08lx)", (unsigned long)hr);
        IMMDevice_Release(device);
    }
    IMMDeviceEnumerator_Release(enumerator); return client;
}
static int format_is_float(const WAVEFORMATEX* f) {
    return f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT || (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && ((const WAVEFORMATEXTENSIBLE*)f)->SubFormat.Data1 == 3);
}
static void test_info(void) {
    const char* T = "info"; IAudioClient* client = wasapi_client(T); if (!client) return;
    WAVEFORMATEX* mix = NULL; REFERENCE_TIME def = 0, min = 0;
    if (SUCCEEDED(IAudioClient_GetMixFormat(client, &mix)) && mix)
        wi_info(T, "mix format rate=%lu channels=%u bits=%u float=%d tag=0x%x", (unsigned long)mix->nSamplesPerSec, mix->nChannels, mix->wBitsPerSample, format_is_float(mix), mix->wFormatTag);
    if (SUCCEEDED(IAudioClient_GetDevicePeriod(client, &def, &min))) wi_info(T, "device period default=%.1f ms minimum=%.1f ms", def / 10000.0, min / 10000.0);
    wi_info(T, "waveOut devices=%u", waveOutGetNumDevs());
    if (mix) CoTaskMemFree(mix);
    IAudioClient_Release(client);
}
static void test_wasapi(const char* mode, double hz, double seconds) {
    char T[32]; snprintf(T, sizeof(T), "wasapi-%.8s", mode); int exclusive = !strncmp(mode, "excl", 4), event_mode = !strcmp(mode, "event") || !strcmp(mode, "exclev");
    IAudioClient* client = wasapi_client(T); if (!client) return;
    WAVEFORMATEX* mix = NULL; WAVEFORMATEX pcm = pcm_format(48000, 2), *format = &pcm; REFERENCE_TIME def = 0, min = 0, latency = 0; HRESULT hr;
    IAudioClient_GetDevicePeriod(client, &def, &min);
    if (exclusive) {
        hr = IAudioClient_IsFormatSupported(client, AUDCLNT_SHAREMODE_EXCLUSIVE, &pcm, NULL);
        if (!wi_check(hr == S_OK, T, "exclusive mode supports 48000 Hz S16 stereo (hr=0x%08lx)", (unsigned long)hr)) { IAudioClient_Release(client); return; }
        hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_EXCLUSIVE, event_mode ? AUDCLNT_STREAMFLAGS_EVENTCALLBACK : 0, event_mode ? def : 2 * def, event_mode ? def : 0, &pcm, NULL);
    } else {
        hr = IAudioClient_GetMixFormat(client, &mix);
        if (!wi_check(SUCCEEDED(hr) && mix, T, "GetMixFormat (hr=0x%08lx)", (unsigned long)hr)) { IAudioClient_Release(client); return; }
        format = mix;
        hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED, event_mode ? AUDCLNT_STREAMFLAGS_EVENTCALLBACK : 0, event_mode ? 0 : 1000000, 0, format, NULL);
    }
    if (!wi_check(SUCCEEDED(hr), T, "IAudioClient::Initialize %s %lu Hz %u ch %u bit%s (hr=0x%08lx)", exclusive ? "exclusive" : "shared", (unsigned long)format->nSamplesPerSec,
                  format->nChannels, format->wBitsPerSample, format_is_float(format) ? " float" : "", (unsigned long)hr)) { IAudioClient_Release(client); return; }
    UINT32 size = 0, padding = 0; IAudioRenderClient* render = NULL; IAudioClock* clock = NULL; HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
    IAudioClient_GetBufferSize(client, &size); IAudioClient_GetStreamLatency(client, &latency);
    if (event_mode) { hr = IAudioClient_SetEventHandle(client, event); wi_check(SUCCEEDED(hr), T, "SetEventHandle (hr=0x%08lx)", (unsigned long)hr); }
    hr = IAudioClient_GetService(client, &IID_IAudioRenderClient, (void**)&render);
    IAudioClient_GetService(client, &IID_IAudioClock, (void**)&clock);
    if (!wi_check(SUCCEEDED(hr) && render, T, "IAudioRenderClient (hr=0x%08lx)", (unsigned long)hr)) { IAudioClient_Release(client); return; }
    unsigned rate = format->nSamplesPerSec, channels = format->nChannels; int is_float = format_is_float(format);
    wi_info(T, "buffer=%u frames (%.1f ms) period default=%.1f ms min=%.1f ms stream latency=%.1f ms", size, size * 1000.0 / rate, def / 10000.0, min / 10000.0, latency / 10000.0);
    struct tone t = tone_make(hz, rate, AMPLITUDE); uint64_t total = (uint64_t)(seconds * rate), written = 0; int errors = 0, timeouts = 0, wakeups = 0, empty = 0;
    double longest = 0, previous = 0, padding_sum = 0; unsigned padding_samples = 0, min_padding = 0xFFFFFFFFu;
    BYTE* data = NULL;
    if (!exclusive || !event_mode) {   /* pre-roll: one buffer of the tone before Start, as games do */
        if (SUCCEEDED(IAudioRenderClient_GetBuffer(render, size, &data))) {
            if (is_float) tone_f32(&t, (float*)data, size, channels); else tone_s16(&t, (short*)data, size, channels);
            IAudioRenderClient_ReleaseBuffer(render, size, 0); written += size;
        } else errors++;
    }
    double start = wi_now(); hr = IAudioClient_Start(client);
    wi_check(SUCCEEDED(hr), T, "IAudioClient::Start (hr=0x%08lx)", (unsigned long)hr);
    previous = start;
    while (written < total && wi_now() - start < seconds + 5) {
        if (event_mode) { if (WaitForSingleObject(event, 2000) != WAIT_OBJECT_0) { timeouts++; break; } }
        else Sleep(10);
        double now = wi_now(); if (now - previous > longest) longest = now - previous; previous = now; wakeups++;
        UINT32 frames = size;
        if (!exclusive || !event_mode) {
            if (FAILED(IAudioClient_GetCurrentPadding(client, &padding))) { errors++; continue; }
            frames = size - padding; padding_sum += padding; padding_samples++; if (padding < min_padding) min_padding = padding;
            if (!padding) empty++;
        }
        if (!frames) continue;
        hr = IAudioRenderClient_GetBuffer(render, frames, &data);
        if (FAILED(hr)) { errors++; continue; }
        if (is_float) tone_f32(&t, (float*)data, frames, channels); else tone_s16(&t, (short*)data, frames, channels);
        if (FAILED(IAudioRenderClient_ReleaseBuffer(render, frames, 0))) errors++;
        written += frames;
    }
    /* drain: wait until the queued frames are played */
    double drain = wi_now();
    while ((!exclusive || !event_mode) && wi_now() - drain < 3) { if (FAILED(IAudioClient_GetCurrentPadding(client, &padding)) || !padding) break; Sleep(5); }
    if (exclusive && event_mode) Sleep((DWORD)(def / 10000) * 2);
    UINT64 position = 0, frequency = 0; if (clock) { IAudioClock_GetFrequency(clock, &frequency); IAudioClock_GetPosition(clock, &position, NULL); }
    double end = wi_now(); IAudioClient_Stop(client); tone_times(T, hz, start, end);
    wi_check(!errors && !timeouts, T, "render loop: %d wake-ups, longest gap %.1f ms (errors=%d event timeouts=%d)", wakeups, longest * 1000, errors, timeouts);
    if (padding_samples) wi_info(T, "padding at wake-up: empty %d times, least %.1f ms, mean %.1f ms", empty, min_padding == 0xFFFFFFFFu ? 0.0 : min_padding * 1000.0 / rate, padding_sum / padding_samples * 1000.0 / rate);
    double played = frequency ? (double)position / (double)frequency : 0, expect = (double)written / rate;
    wi_check(clock && played > expect - 0.1 && played < expect + 0.05, T, "IAudioClock position reaches the written audio (%.3f s of %.3f s)", played, expect);
    wi_check(end - start > expect - 0.35 && end - start < expect + 0.6, T, "%.2f s of audio is consumed in %.2f s (%.0f ms still queued below the API at the end)", expect, end - start, (expect - (end - start)) * 1000);
    if (clock) IAudioClock_Release(clock);
    IAudioRenderClient_Release(render); IAudioClient_Release(client); CloseHandle(event); if (mix) CoTaskMemFree(mix);
}

/* ---------------------------------------------------------------- latency bursts
 * A game's sound effect: a 60 ms tone started on a stream that is already running (silence). "WI MARK burst api=.. n=.."
 * is printed the moment the API call that plays it returns; the host test compares when that line reached the serial log
 * with when the tone reached QEMU's audio output. */
static void burst_fill(short* out, unsigned frames, double hz, unsigned rate, unsigned channels) {
    struct tone t = tone_make(hz, rate, 0.5);
    for (unsigned i = 0; i < frames; i++) {
        double ramp = i < rate / 500 ? (double)i / (rate / 500) : frames - i < rate / 500 ? (double)(frames - i) / (rate / 500) : 1.0;
        short v = (short)lrint(tone_next(&t) / 0.5 * 0.5 * ramp * 32767.0); for (unsigned c = 0; c < channels; c++) *out++ = v;
    }
}
static void burst_mark(const char* api, int n) { printf("WI MARK burst api=%s n=%d t=%.4f\n", api, n, wi_now()); fflush(stdout); }
static void test_burst(const char* api, double hz, int count) {
    char T[32]; snprintf(T, sizeof(T), "burst-%.12s", api); enum { RATE = 44100, FRAMES = RATE * 60 / 1000 }; static short burst[FRAMES * 2]; int played = 0;
    burst_fill(burst, FRAMES, hz, RATE, 2);
    if (!strcmp(api, "dsound")) {
        IDirectSound8* ds = ds_open(T); if (!ds) return;
        IDirectSoundBuffer* keep = ds_buffer(ds, T, RATE, 2, RATE, DSBCAPS_STATIC); IDirectSoundBuffer* shot = ds_buffer(ds, T, RATE, 2, FRAMES, DSBCAPS_STATIC);
        if (keep && shot) {
            ds_write(keep, NULL, 0, RATE, 2, 1); IDirectSoundBuffer_Play(keep, 0, 0, DSBPLAY_LOOPING);          /* a silent stream keeps the device running */
            void *a = NULL, *b = NULL; DWORD an = 0, bn = 0;
            if (SUCCEEDED(IDirectSoundBuffer_Lock(shot, 0, FRAMES * 4, &a, &an, &b, &bn, 0))) { memcpy(a, burst, an); IDirectSoundBuffer_Unlock(shot, a, an, b, bn); }
            Sleep(1200);
            for (int i = 0; i < count; i++) {
                IDirectSoundBuffer_SetCurrentPosition(shot, 0);
                if (SUCCEEDED(IDirectSoundBuffer_Play(shot, 0, 0, 0))) { burst_mark(api, i); played++; }
                Sleep(450 + (DWORD)(i * 37 % 200));
            }
            IDirectSoundBuffer_Stop(keep);
        }
        if (keep) IDirectSoundBuffer_Release(keep);
        if (shot) IDirectSoundBuffer_Release(shot);
        IDirectSound8_Release(ds);
    } else if (!strcmp(api, "xa2")) {
        HMODULE module = LoadLibraryA("xaudio2_9.dll"); void *engine = NULL, *master = NULL, *voice = NULL; WAVEFORMATEX format = pcm_format(RATE, 2);
        HRESULT (WINAPI *create)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR) = module ? (void*)GetProcAddress(module, "XAudio2Create") : NULL;
        CoInitializeEx(NULL, COINIT_MULTITHREADED);
        if (!create || FAILED(create((IXAudio2**)&engine, 0, XAUDIO2_DEFAULT_PROCESSOR)) ||
            FAILED(IXAudio2_CreateMasteringVoice((IXAudio2*)engine, (IXAudio2MasteringVoice**)&master, 2, RATE, 0, NULL, NULL, AudioCategory_GameEffects)) ||
            FAILED(VT(engine, 5, xa_create_source)(engine, &voice, &format, 0, 2.0f, NULL, NULL, NULL))) { wi_check(0, T, "XAudio2 2.9 engine, mastering voice and source voice"); return; }
        VT(voice, 19, xa_start)(voice, 0, 0); Sleep(1200);
        for (int i = 0; i < count; i++) {
            XAUDIO2_BUFFER buffer; memset(&buffer, 0, sizeof(buffer)); buffer.AudioBytes = FRAMES * 4; buffer.pAudioData = (const BYTE*)burst;
            if (SUCCEEDED(VT(voice, 21, xa_submit)(voice, &buffer, NULL))) { burst_mark(api, i); played++; }
            Sleep(450 + (DWORD)(i * 37 % 200));
        }
        VT(voice, 18, xa_destroy)(voice); VT(master, 18, xa_destroy)(master); VT(engine, 2, xa_release)(engine);
    } else if (!strcmp(api, "wasapi")) {
        IAudioClient* client = wasapi_client(T); WAVEFORMATEX* mix = NULL; IAudioRenderClient* render = NULL; UINT32 size = 0, padding = 0; HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!client || FAILED(IAudioClient_GetMixFormat(client, &mix)) || FAILED(IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, mix, NULL)) ||
            FAILED(IAudioClient_SetEventHandle(client, event)) || FAILED(IAudioClient_GetBufferSize(client, &size)) || FAILED(IAudioClient_GetService(client, &IID_IAudioRenderClient, (void**)&render))) {
            wi_check(0, T, "WASAPI shared event-driven stream"); return; }
        unsigned rate = mix->nSamplesPerSec, channels = mix->nChannels, length = rate * 60 / 1000, left = 0; int is_float = format_is_float(mix), next = 0;
        struct tone t = tone_make(hz, rate, 0.5); double start = wi_now(), due = start + 1.2; IAudioClient_Start(client);
        while (next < count || left) {
            if (WaitForSingleObject(event, 2000) != WAIT_OBJECT_0) break;
            if (FAILED(IAudioClient_GetCurrentPadding(client, &padding))) break;
            UINT32 frames = size - padding; BYTE* data = NULL; int started = 0;
            if (!frames || FAILED(IAudioRenderClient_GetBuffer(render, frames, &data))) continue;
            if (!left && next < count && wi_now() >= due) { left = length; t.phase = 0; started = 1; }
            UINT32 tone_frames = left < frames ? left : frames;
            if (is_float) { tone_f32(&t, (float*)data, tone_frames, channels); memset((float*)data + tone_frames * channels, 0, (frames - tone_frames) * channels * sizeof(float)); }
            else { tone_s16(&t, (short*)data, tone_frames, channels); memset((short*)data + tone_frames * channels, 0, (frames - tone_frames) * channels * sizeof(short)); }
            left -= tone_frames; IAudioRenderClient_ReleaseBuffer(render, frames, 0);
            if (started) { burst_mark(api, next); played++; due = wi_now() + 0.45 + (next * 37 % 200) / 1000.0; next++; }
        }
        Sleep(700);                                   /* the last burst is still queued */
        IAudioClient_Stop(client); IAudioRenderClient_Release(render); IAudioClient_Release(client); CoTaskMemFree(mix); CloseHandle(event);
    }
    Sleep(400);
    wi_check(played == count, T, "%d of %d bursts played (%.0f Hz, 60 ms each)", played, count, hz);
}

/* ---------------------------------------------------------------- CPU burner */
static volatile LONG burn_stop;
static DWORD WINAPI burner(void* argument) { volatile double x = 1; (void)argument; while (!burn_stop) for (int i = 0; i < 100000; i++) x = x * 1.0000001 + 0.5; return 0; }
static void test_burn(int threads, double seconds) {
    HANDLE handle[64]; if (threads > 64) threads = 64;
    for (int i = 0; i < threads; i++) handle[i] = CreateThread(NULL, 0, burner, NULL, 0, NULL);
    wi_info("burn", "threads=%d seconds=%.1f started", threads, seconds);
    Sleep((DWORD)(seconds * 1000)); burn_stop = 1;
    WaitForMultipleObjects((DWORD)threads, handle, TRUE, 5000);
    wi_info("burn", "done");
}

int main(int argc, char** argv) {
    const char* test = argc > 1 ? argv[1] : "";
    #define ARG(n, fallback) (argc > (n) ? atof(argv[n]) : (fallback))
    wi_info(test, "start bits=%d", WI_BITS);
    if (!strcmp(test, "info")) test_info();
    else if (!strcmp(test, "waveout")) test_waveout(ARG(2, 400), ARG(3, 2));
    else if (!strcmp(test, "dsstatic")) test_dsstatic(ARG(2, 500), ARG(3, 2));
    else if (!strcmp(test, "dsstream")) test_dsstream(ARG(2, 600), ARG(3, 2));
    else if (!strcmp(test, "dsloop")) test_dsloop(ARG(2, 700), ARG(3, 2));
    else if (!strcmp(test, "dsmulti")) test_dsmulti((int)ARG(2, 4), ARG(3, 800), ARG(4, 150), ARG(5, 2));
    else if (!strcmp(test, "ds3d")) test_ds3d(ARG(2, 1400), ARG(3, 3));
    else if (!strcmp(test, "xa2") && argc > 2) test_xaudio2(argv[2], ARG(3, 1600), ARG(4, 2));
    else if (!strcmp(test, "wasapi") && argc > 2) test_wasapi(argv[2], ARG(3, 2000), ARG(4, 2));
    else if (!strcmp(test, "burn")) test_burn((int)ARG(2, 2), ARG(3, 5));
    else if (!strcmp(test, "burst") && argc > 2) test_burst(argv[2], ARG(3, 1000), (int)ARG(4, 12));
    else { printf("usage: wisound info|waveout|dsstatic|dsstream|dsloop|dsmulti|ds3d|xa2|wasapi|burn ...\n"); return 2; }
    char name[48]; snprintf(name, sizeof(name), "wisound-%s", test);
    return wi_summary(name);
}
