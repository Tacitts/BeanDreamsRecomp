/* Audio: decode the game's AAC (.m4a) files with Windows Media Foundation and mix them in an
 * SDL audio callback. Sounds are decoded once at loadSound. Music is streamed: a background
 * thread decodes into a buffer sized from the track's duration while the mixer is playing it. */
#define COBJMACROS
#define WINVER 0x0A00          /* Windows 10 */
#define _WIN32_WINNT 0x0A00
#include "rt.h"

#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <shlwapi.h>
#include <SDL3/SDL.h>

#define OUT_RATE 48000

/* Exported by mfplat.dll (and in MinGW's import library) but missing from MinGW's mfidl.h. */
HRESULT WINAPI MFCreateMFByteStreamOnStream(IStream *stream, IMFByteStream **out);

typedef struct { float *pcm; int64_t frames; int rate; } Clip;   /* interleaved stereo */

/* ------------------------------------------------------------ Media Foundation */

static volatile LONG mf_state;   /* 0 = not started, 1 = ok, 2 = failed */

void rt_mf_init(void) {
    if (mf_state) return;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) { rt_log("audio: Media Foundation is not available"); mf_state = 2; }
    else mf_state = 1;
}

typedef struct { IStream *stream; IMFByteStream *bs; IMFSourceReader *reader; int channels, rate; int64_t duration_frames; } Reader;

static void reader_close(Reader *r) {
    if (r->reader) IMFSourceReader_Release(r->reader);
    if (r->bs) IMFByteStream_Release(r->bs);
    if (r->stream) IStream_Release(r->stream);
    memset(r, 0, sizeof *r);
}

static int reader_open(Reader *r, const void *data, size_t len) {
    memset(r, 0, sizeof *r);
    rt_mf_init();
    if (mf_state != 1) return 0;
    IMFMediaType *type = NULL, *cur = NULL;
    int ok = 0;
    r->stream = SHCreateMemStream(data, (UINT)len);
    if (!r->stream || FAILED(MFCreateMFByteStreamOnStream(r->stream, &r->bs))) goto done;
    if (FAILED(MFCreateSourceReaderFromByteStream(r->bs, NULL, &r->reader))) goto done;
    IMFSourceReader_SetStreamSelection(r->reader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    IMFSourceReader_SetStreamSelection(r->reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
    MFCreateMediaType(&type);
    IMFMediaType_SetGUID(type, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    IMFMediaType_SetGUID(type, &MF_MT_SUBTYPE, &MFAudioFormat_Float);
    if (FAILED(IMFSourceReader_SetCurrentMediaType(r->reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, type))) goto done;
    IMFSourceReader_GetCurrentMediaType(r->reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur);
    UINT32 ch = 0, rate = 0;
    IMFMediaType_GetUINT32(cur, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
    IMFMediaType_GetUINT32(cur, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
    r->channels = (int)ch;
    r->rate = (int)rate;
    PROPVARIANT var;
    PropVariantInit(&var);
    if (SUCCEEDED(IMFSourceReader_GetPresentationAttribute(r->reader, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION, &var)))
        r->duration_frames = (int64_t)(var.uhVal.QuadPart * (ULONGLONG)rate / 10000000ull);
    PropVariantClear(&var);
    ok = ch >= 1 && rate > 0;
done:
    if (cur) IMFMediaType_Release(cur);
    if (type) IMFMediaType_Release(type);
    if (!ok) reader_close(r);
    return ok;
}

/* Decode the next chunk; calls emit(user, stereo frames, count). Returns 0 at the end. */
static int reader_next(Reader *r, void (*emit)(void *, const float *, int64_t), void *user) {
    for (;;) {
        DWORD flags = 0;
        IMFSample *sample = NULL;
        if (FAILED(IMFSourceReader_ReadSample(r->reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, NULL, &flags, NULL, &sample)))
            return 0;
        int got = 0;
        if (sample) {
            IMFMediaBuffer *buf = NULL;
            if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(sample, &buf))) {
                BYTE *p; DWORD n;
                if (SUCCEEDED(IMFMediaBuffer_Lock(buf, &p, NULL, &n))) {
                    int64_t frames = n / (sizeof(float) * (DWORD)r->channels);
                    float tmp[2048 * 2];
                    const float *src = (const float *)p;
                    for (int64_t done = 0; done < frames;) {
                        int64_t k = frames - done > 2048 ? 2048 : frames - done;
                        for (int64_t i = 0; i < k; i++) {
                            const float *s = src + (done + i) * r->channels;
                            tmp[i * 2] = s[0];
                            tmp[i * 2 + 1] = r->channels > 1 ? s[1] : s[0];
                        }
                        emit(user, tmp, k);
                        done += k;
                    }
                    got = frames > 0;
                    IMFMediaBuffer_Unlock(buf);
                }
                IMFMediaBuffer_Release(buf);
            }
            IMFSample_Release(sample);
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return 0;
        if (got) return 1;
    }
}

static void clip_append(void *user, const float *pcm, int64_t frames) {
    Clip *c = user;
    size_t need = (size_t)(c->frames + frames) * 2;
    c->pcm = realloc(c->pcm, need * sizeof(float));
    memcpy(c->pcm + c->frames * 2, pcm, (size_t)frames * 2 * sizeof(float));
    c->frames += frames;
}

static int load_clip(const char *path, Clip *out) {
    memset(out, 0, sizeof *out);
    size_t len;
    void *data = rt_apk_read(path, &len);
    if (!data) return 0;
    Reader r;
    int ok = 0;
    if (reader_open(&r, data, len)) {
        out->rate = r.rate;
        while (reader_next(&r, clip_append, out)) {}
        ok = out->frames > 0;
        reader_close(&r);
    }
    free(data);
    if (!ok) rt_log("audio: could not decode %s", path);
    else if (rt_verbose) rt_log("audio: decoded %s: %.2f s at %d Hz", path, (double)out->frames / out->rate, out->rate);
    return ok;
}

/* ------------------------------------------------------------ streamed music */

typedef struct {
    float *pcm;
    int64_t cap;
    volatile int64_t decoded;      /* frames available to the mixer */
    volatile LONG ready, done, cancel, refs;
    int rate;
    void *data;
    size_t len;
} Music;

static void music_release(Music *m) {
    if (InterlockedDecrement(&m->refs) == 0) { free(m->pcm); free(m->data); free(m); }
}

static void music_emit(void *user, const float *pcm, int64_t frames) {
    Music *m = user;
    int64_t at = m->decoded;
    if (at + frames > m->cap) frames = m->cap - at;   /* duration estimate exceeded: drop the tail */
    if (frames <= 0) return;
    memcpy(m->pcm + at * 2, pcm, (size_t)frames * 2 * sizeof(float));
    InterlockedExchange64((volatile LONG64 *)&m->decoded, at + frames);
}

static int SDLCALL music_thread(void *p) {
    Music *m = p;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    Reader r;
    if (reader_open(&r, m->data, m->len)) {
        int64_t frames = r.duration_frames > 0 ? r.duration_frames + r.rate : (int64_t)r.rate * 600;
        m->pcm = malloc((size_t)frames * 2 * sizeof(float));
        m->cap = m->pcm ? frames : 0;
        m->rate = r.rate;
        InterlockedExchange(&m->ready, 1);
        while (!m->cancel && reader_next(&r, music_emit, m)) {}
        reader_close(&r);
    } else {
        rt_log("audio: could not decode music");
    }
    InterlockedExchange(&m->done, 1);
    music_release(m);
    return 0;
}

/* ------------------------------------------------------------ mixer state */

typedef struct { char *name; Clip clip; } Sound;
typedef struct {
    int active;
    int64_t id;
    Clip *clip;
    double pos;           /* in source frames */
    float volume, pitch;
    int loop;
} Voice;

#define MAX_SOUNDS 160
#define MAX_VOICES 64
static Sound sounds[MAX_SOUNDS];
static int n_sounds;
static Voice voices[MAX_VOICES];
static int64_t next_voice_id = 1;

static Music *music;
static double music_pos;
static int music_playing, music_loop, music_enabled = 1;
static float music_volume = 1.0f, master_volume = 1.0f;

static SDL_Mutex *mix_lock;
static SDL_AudioStream *out_stream;
static void (*sound_listener)(const char *name);

static void mix(float *out, int frames) {
    memset(out, 0, sizeof(float) * 2 * (size_t)frames);
    SDL_LockMutex(mix_lock);
    for (int v = 0; v < MAX_VOICES; v++) {
        Voice *vc = &voices[v];
        if (!vc->active) continue;
        double step = (double)vc->clip->rate / OUT_RATE * vc->pitch;
        for (int i = 0; i < frames; i++) {
            int64_t k = (int64_t)vc->pos;
            if (k >= vc->clip->frames) {
                if (vc->loop) { vc->pos -= (double)vc->clip->frames; k = (int64_t)vc->pos; }
                else { vc->active = 0; break; }
            }
            out[i * 2] += vc->clip->pcm[k * 2] * vc->volume;
            out[i * 2 + 1] += vc->clip->pcm[k * 2 + 1] * vc->volume;
            vc->pos += step;
        }
    }
    Music *m = music;
    if (m && m->ready && music_playing && music_enabled) {
        double step = (double)m->rate / OUT_RATE;
        for (int i = 0; i < frames; i++) {
            int64_t k = (int64_t)music_pos;
            int64_t avail = m->decoded;
            if (k >= avail) {
                if (!m->done) break;                                 /* decoder catching up: silence */
                if (music_loop && avail > 0) { music_pos = 0; k = 0; }
                else { music_playing = 0; break; }
            }
            out[i * 2] += m->pcm[k * 2] * music_volume;
            out[i * 2 + 1] += m->pcm[k * 2 + 1] * music_volume;
            music_pos += step;
        }
    }
    SDL_UnlockMutex(mix_lock);
    for (int i = 0; i < frames * 2; i++) {          /* master volume + soft clip */
        float x = out[i] * master_volume;
        out[i] = x > 1.0f ? 1.0f : x < -1.0f ? -1.0f : x;
    }
}

static void SDLCALL audio_callback(void *ud, SDL_AudioStream *stream, int additional, int total) {
    (void)ud; (void)total;
    static float buf[4096 * 2];
    int frames = additional / (int)(sizeof(float) * 2);
    while (frames > 0) {
        int n = frames > 4096 ? 4096 : frames;
        mix(buf, n);
        SDL_PutAudioStreamData(stream, buf, n * (int)sizeof(float) * 2);
        frames -= n;
    }
}

void rt_audio_init(void) {
    mix_lock = SDL_CreateMutex();
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) { rt_log("audio: %s", SDL_GetError()); return; }
    SDL_AudioSpec spec = {SDL_AUDIO_F32, 2, OUT_RATE};
    out_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, audio_callback, NULL);
    if (!out_stream) { rt_log("audio: no output device (%s)", SDL_GetError()); return; }
    SDL_ResumeAudioStreamDevice(out_stream);
    rt_log("audio: output at %d Hz", OUT_RATE);
}

void rt_audio_master_volume(float v) { master_volume = v < 0 ? 0 : v > 1 ? 1 : v; }
void rt_audio_set_sound_listener(void (*fn)(const char *name)) { sound_listener = fn; }

/* ------------------------------------------------------------ API used by the platform layer */

static Sound *find_sound(const char *name) {
    for (int i = 0; i < n_sounds; i++) if (sounds[i].name && !strcmp(sounds[i].name, name)) return &sounds[i];
    return NULL;
}

void rt_audio_load_sound(const char *name, const char *path) {
    if (find_sound(name)) return;
    if (n_sounds >= MAX_SOUNDS) { rt_log("audio: too many sounds"); return; }
    Clip clip;
    if (!load_clip(path, &clip)) return;
    if (mix_lock) SDL_LockMutex(mix_lock);
    sounds[n_sounds].name = _strdup(name);
    sounds[n_sounds].clip = clip;
    n_sounds++;
    if (mix_lock) SDL_UnlockMutex(mix_lock);
}

void rt_audio_unload_sound(const char *name) {
    (void)name;  /* clips stay cached: they are small and the game reloads the same set */
}

int64_t rt_audio_play_sound(const char *name, float volume, float pitch, int loop) {
    Sound *s = find_sound(name);
    if (!s) { rt_log("audio: playSound of unknown sound %s", name); return 0; }
    if (sound_listener) sound_listener(name);
    if (!mix_lock) return 0;
    SDL_LockMutex(mix_lock);
    int slot = -1;
    for (int i = 0; i < MAX_VOICES; i++) if (!voices[i].active) { slot = i; break; }
    int64_t id = 0;
    if (slot >= 0) {
        Voice *v = &voices[slot];
        v->active = 1; v->id = id = next_voice_id++; v->clip = &s->clip; v->pos = 0;
        v->volume = volume; v->pitch = pitch > 0 ? pitch : 1.0f; v->loop = loop;
    }
    SDL_UnlockMutex(mix_lock);
    return id;
}

static Voice *find_voice(int64_t id) {
    for (int i = 0; i < MAX_VOICES; i++) if (voices[i].active && voices[i].id == id) return &voices[i];
    return NULL;
}

#define WITH_LOCK(code) do { if (mix_lock) { SDL_LockMutex(mix_lock); code; SDL_UnlockMutex(mix_lock); } } while (0)

void rt_audio_stop_sound(int64_t id) { WITH_LOCK(Voice *v = find_voice(id); if (v) v->active = 0); }
void rt_audio_set_volume(int64_t id, float vol) { WITH_LOCK(Voice *v = find_voice(id); if (v) v->volume = vol); }
void rt_audio_set_pitch(int64_t id, float p) { WITH_LOCK(Voice *v = find_voice(id); if (v && p > 0) v->pitch = p); }
int rt_audio_playing(int64_t id) { int r = 0; WITH_LOCK(r = find_voice(id) != NULL); return r; }
float rt_audio_get_volume(int64_t id) { float r = 0; WITH_LOCK(Voice *v = find_voice(id); r = v ? v->volume : 0); return r; }
float rt_audio_get_pitch(int64_t id) { float r = 1; WITH_LOCK(Voice *v = find_voice(id); r = v ? v->pitch : 1); return r; }

void rt_audio_play_music(const char *path, int loop) {
    size_t len;
    void *data = rt_apk_read(path, &len);
    if (!data) return;
    Music *m = calloc(1, sizeof *m);
    m->data = data;
    m->len = len;
    m->refs = 2;   /* decoder thread + mixer */
    Music *old = NULL;
    if (mix_lock) SDL_LockMutex(mix_lock);
    old = music;
    music = m; music_pos = 0; music_playing = 1; music_loop = loop;
    if (mix_lock) SDL_UnlockMutex(mix_lock);
    if (old) { InterlockedExchange(&old->cancel, 1); music_release(old); }
    SDL_Thread *t = SDL_CreateThread(music_thread, "bdr-music", m);
    if (t) SDL_DetachThread(t);
    else { rt_log("audio: cannot start the music decoder"); InterlockedExchange(&m->done, 1); music_release(m); }
}

void rt_audio_stop_music(void) { WITH_LOCK(music_playing = 0); }
void rt_audio_music_volume(float v) { music_volume = v; }
void rt_audio_music_enabled(int on) { music_enabled = on; }
float rt_audio_music_time(void) {
    float t = 0;
    WITH_LOCK(t = music && music->rate ? (float)(music_pos / music->rate) : 0.0f);
    return t;
}
