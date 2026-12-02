/* FFmpeg decoding from memory (media.c). The data must stay alive until media_close. */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct Media Media;

Media *media_open(const void *data, size_t len, int video);   /* the best audio (0) or video (1) stream */
void media_close(Media *m);

/* audio: interleaved stereo float at media_rate(); emit gets each decoded chunk. Returns 0 at the end. */
int media_rate(const Media *m);
int64_t media_duration_frames(const Media *m);   /* 0 if unknown */
int media_audio_next(Media *m, void (*emit)(void *user, const float *pcm, int64_t frames), void *user);

/* video: the next frame as RGBA (width*height*4) and its time in seconds. Returns 0 at the end. */
int media_width(const Media *m);
int media_height(const Media *m);
int media_video_next(Media *m, uint8_t *rgba, double *pts);
