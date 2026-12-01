/* Video playback for the game's intro / cutscenes (.mp4 inside the APK) with Media Foundation.
 * Frames are decoded on the main thread as the clock reaches them and drawn with the overlay
 * renderer; the soundtrack is decoded separately and played through the audio mixer. */
#define COBJMACROS
#define WINVER 0x0A00
#define _WIN32_WINNT 0x0A00
#include "rt.h"

#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shlwapi.h>
#include <SDL3/SDL.h>

HRESULT WINAPI MFCreateMFByteStreamOnStream(IStream *stream, IMFByteStream **out);
void rt_mf_init(void);

static struct {
    int playing;
    void *data;
    IStream *stream;
    IMFByteStream *bs;
    IMFSourceReader *reader;
    int w, h, stride;
    uint8_t *rgba;
    unsigned tex;
    uint64_t start_ns;
    int64_t next_ts;       /* 100 ns units of the frame waiting to be shown */
    int have_frame, eos;
    int64_t audio_voice;
} V;

int rt_video_playing(void) { return V.playing; }

static void release_all(void) {
    if (V.reader) IMFSourceReader_Release(V.reader);
    if (V.bs) IMFByteStream_Release(V.bs);
    if (V.stream) IStream_Release(V.stream);
    free(V.data);
    free(V.rgba);
    if (V.tex) rt_overlay_texture_free(V.tex);
    if (V.audio_voice) rt_audio_stop_sound(V.audio_voice);
    memset(&V, 0, sizeof V);
}

void rt_video_stop(void) {
    if (V.playing) rt_log("video: finished");
    release_all();
}

/* Decode the next frame into V.rgba; returns 0 at the end of the stream. */
static int read_frame(void) {
    for (;;) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample *sample = NULL;
        if (FAILED(IMFSourceReader_ReadSample(V.reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &ts, &sample)))
            return 0;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { if (sample) IMFSample_Release(sample); return 0; }
        if (!sample) continue;
        IMFMediaBuffer *buf = NULL;
        if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(sample, &buf))) {
            BYTE *p; DWORD n;
            if (SUCCEEDED(IMFMediaBuffer_Lock(buf, &p, NULL, &n))) {
                int stride = V.stride ? V.stride : V.w * 4;
                for (int y = 0; y < V.h; y++) {
                    const uint8_t *src = stride > 0 ? p + (size_t)y * stride : p + (size_t)(V.h - 1 - y) * (-stride);
                    uint8_t *dst = V.rgba + (size_t)y * V.w * 4;
                    if ((size_t)(src - p) + (size_t)V.w * 4 > n) break;
                    for (int x = 0; x < V.w; x++) {          /* RGB32 is B,G,R,X */
                        dst[x * 4] = src[x * 4 + 2];
                        dst[x * 4 + 1] = src[x * 4 + 1];
                        dst[x * 4 + 2] = src[x * 4];
                        dst[x * 4 + 3] = 255;
                    }
                }
                IMFMediaBuffer_Unlock(buf);
            }
            IMFMediaBuffer_Release(buf);
        }
        IMFSample_Release(sample);
        V.next_ts = ts;
        return 1;
    }
}

void rt_video_play(const char *path) {
    release_all();
    size_t len;
    V.data = rt_apk_read(path, &len);
    if (!V.data) return;
    rt_mf_init();
    IMFAttributes *attr = NULL;
    IMFMediaType *type = NULL, *cur = NULL;
    V.stream = SHCreateMemStream(V.data, (UINT)len);
    if (!V.stream || FAILED(MFCreateMFByteStreamOnStream(V.stream, &V.bs))) goto fail;
    MFCreateAttributes(&attr, 1);
    IMFAttributes_SetUINT32(attr, &MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    if (FAILED(MFCreateSourceReaderFromByteStream(V.bs, attr, &V.reader))) goto fail;
    IMFSourceReader_SetStreamSelection(V.reader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    IMFSourceReader_SetStreamSelection(V.reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    MFCreateMediaType(&type);
    IMFMediaType_SetGUID(type, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(type, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
    if (FAILED(IMFSourceReader_SetCurrentMediaType(V.reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, type))) goto fail;
    IMFSourceReader_GetCurrentMediaType(V.reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur);
    UINT64 size = 0;
    IMFMediaType_GetUINT64(cur, &MF_MT_FRAME_SIZE, &size);
    V.w = (int)(size >> 32); V.h = (int)(size & 0xFFFFFFFF);
    UINT32 stride = 0;
    if (SUCCEEDED(IMFMediaType_GetUINT32(cur, &MF_MT_DEFAULT_STRIDE, &stride))) V.stride = (int32_t)stride;
    if (V.w <= 0 || V.h <= 0) goto fail;
    V.rgba = calloc((size_t)V.w * V.h, 4);
    V.tex = rt_overlay_texture(V.w, V.h, V.rgba, 0);
    V.playing = 1;
    V.have_frame = read_frame();
    if (V.have_frame) rt_overlay_texture_update(V.tex, V.w, V.h, V.rgba);
    rt_audio_load_sound(path, path);   /* the soundtrack (decoder picks the audio stream) */
    V.audio_voice = rt_audio_play_sound(path, 1.0f, 1.0f, 0);
    V.start_ns = SDL_GetTicksNS();
    rt_log("video: playing %s (%dx%d)", path, V.w, V.h);
    if (attr) IMFAttributes_Release(attr);
    if (type) IMFMediaType_Release(type);
    if (cur) IMFMediaType_Release(cur);
    return;
fail:
    rt_log("video: cannot play %s", path);
    if (attr) IMFAttributes_Release(attr);
    if (type) IMFMediaType_Release(type);
    if (cur) IMFMediaType_Release(cur);
    release_all();
}

/* Draw the current video frame into the window; called instead of rendering the game. */
void rt_video_frame(int win_w, int win_h) {
    if (!V.playing) return;
    int64_t now = (int64_t)((SDL_GetTicksNS() - V.start_ns) / 100);   /* 100 ns */
    int updated = 0;
    while (V.have_frame && V.next_ts <= now) {
        updated = 1;
        int more = read_frame();
        if (!more) { V.have_frame = 0; V.eos = 1; break; }
        if (V.next_ts > now) break;   /* newly decoded frame is in the future: show it next time */
    }
    if (updated) rt_overlay_texture_update(V.tex, V.w, V.h, V.rgba);
    rt_overlay_begin(win_w, win_h);
    rt_overlay_clear(0, 0, 0);
    float scale = (float)win_w / V.w < (float)win_h / V.h ? (float)win_w / V.w : (float)win_h / V.h;
    float dw = V.w * scale, dh = V.h * scale;
    rt_overlay_quad(V.tex, (win_w - dw) / 2, (win_h - dh) / 2, dw, dh, 0, 0, 1, 1, 1, 1, 1, 1);
    rt_overlay_end();
    if (V.eos && !rt_audio_playing(V.audio_voice)) rt_video_stop();
    else if (V.eos && now > V.next_ts + 20000000) rt_video_stop();   /* safety: 2 s after the last frame */
}
