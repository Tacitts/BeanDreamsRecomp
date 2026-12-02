/* Video playback for the game's intro / cutscenes (.mp4 inside the APK), decoded with FFmpeg (media.c).
 * Frames are decoded on the main thread as the clock reaches them and drawn with the overlay
 * renderer; the soundtrack is decoded separately and played through the audio mixer. */
#include "rt.h"
#include "media.h"

#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>

static struct {
    int playing;
    void *data;
    Media *media;
    int w, h;
    uint8_t *rgba, *next;  /* the frame on screen, and the decoded one waiting for its time */
    unsigned tex;
    uint64_t start_ns;
    double next_pts;       /* seconds */
    int have_next, eos;
    int64_t audio_voice;
} V;

int rt_video_playing(void) { return V.playing; }

static void release_all(void) {
    media_close(V.media);
    free(V.data);
    free(V.rgba);
    free(V.next);
    if (V.tex) rt_overlay_texture_free(V.tex);
    if (V.audio_voice) rt_audio_stop_sound(V.audio_voice);
    memset(&V, 0, sizeof V);
}

void rt_video_stop(void) {
    if (V.playing) rt_log("video: finished");
    release_all();
}

static void decode_next(void) { V.have_next = media_video_next(V.media, V.next, &V.next_pts); }

void rt_video_play(const char *path) {
    release_all();
    size_t len;
    V.data = rt_apk_read(path, &len);
    if (!V.data) return;
    V.media = media_open(V.data, len, 1);
    if (!V.media) { rt_log("video: cannot play %s", path); release_all(); return; }
    V.w = media_width(V.media);
    V.h = media_height(V.media);
    V.rgba = calloc((size_t)V.w * V.h, 4);
    V.next = calloc((size_t)V.w * V.h, 4);
    for (size_t i = 0; i < (size_t)V.w * V.h; i++) V.rgba[i * 4 + 3] = 255;   /* black until the first frame */
    V.tex = rt_overlay_texture(V.w, V.h, V.rgba, 0);
    V.playing = 1;
    decode_next();
    rt_audio_load_sound(path, path);   /* the soundtrack (the decoder picks the audio stream) */
    V.audio_voice = rt_audio_play_sound(path, 1.0f, 1.0f, 0);
    V.start_ns = SDL_GetTicksNS();
    rt_log("video: playing %s (%dx%d)", path, V.w, V.h);
}

/* Draw the current video frame into the window; called instead of rendering the game. */
void rt_video_frame(int win_w, int win_h) {
    if (!V.playing) return;
    double now = (SDL_GetTicksNS() - V.start_ns) / 1e9;
    int updated = 0;
    while (V.have_next && V.next_pts <= now) {   /* show the latest frame whose time has come */
        uint8_t *t = V.rgba; V.rgba = V.next; V.next = t;
        updated = 1;
        decode_next();
    }
    if (!V.have_next) V.eos = 1;
    if (updated) rt_overlay_texture_update(V.tex, V.w, V.h, V.rgba);
    rt_overlay_begin(win_w, win_h);
    rt_overlay_clear(0, 0, 0);
    float scale = (float)win_w / V.w < (float)win_h / V.h ? (float)win_w / V.w : (float)win_h / V.h;
    float dw = V.w * scale, dh = V.h * scale;
    rt_overlay_quad(V.tex, (win_w - dw) / 2, (win_h - dh) / 2, dw, dh, 0, 0, 1, 1, 1, 1, 1, 1);
    rt_overlay_end();
    if (V.eos && !rt_audio_playing(V.audio_voice)) rt_video_stop();
    else if (V.eos && now > V.next_pts + 2) rt_video_stop();   /* safety: 2 s after the last frame */
}
