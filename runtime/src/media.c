/* Decoding the game's audio (.ogg/.m4a/.wav) and video (.mp4) from memory with FFmpeg (LGPL, shared
 * libraries next to the executable). Used by audio.c and video.c; the same on every system. */
#include "rt.h"
#include "media.h"

#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

struct Media {
    const uint8_t *data;
    size_t len, pos;
    AVIOContext *io;
    AVFormatContext *fmt;
    AVCodecContext *dec;
    AVPacket *pkt;
    AVFrame *frame;
    SwrContext *swr;
    struct SwsContext *sws;
    int stream, video, eof;
    int rate, w, h;
    int64_t duration_frames;
    double time_base;
    float *conv;
    int conv_cap;
};

static int io_read(void *opaque, uint8_t *buf, int size) {
    Media *m = opaque;
    size_t left = m->len - m->pos;
    if (!left) return AVERROR_EOF;
    if ((size_t)size > left) size = (int)left;
    memcpy(buf, m->data + m->pos, (size_t)size);
    m->pos += (size_t)size;
    return size;
}

static int64_t io_seek(void *opaque, int64_t off, int whence) {
    Media *m = opaque;
    if (whence == AVSEEK_SIZE) return (int64_t)m->len;
    whence &= ~AVSEEK_FORCE;
    int64_t p = whence == SEEK_SET ? off : whence == SEEK_CUR ? (int64_t)m->pos + off : whence == SEEK_END ? (int64_t)m->len + off : -1;
    if (p < 0 || p > (int64_t)m->len) return -1;
    m->pos = (size_t)p;
    return p;
}

void media_close(Media *m) {
    if (!m) return;
    sws_freeContext(m->sws);
    swr_free(&m->swr);
    av_frame_free(&m->frame);
    av_packet_free(&m->pkt);
    avcodec_free_context(&m->dec);
    if (m->fmt) avformat_close_input(&m->fmt);
    if (m->io) { av_freep(&m->io->buffer); avio_context_free(&m->io); }
    free(m->conv);
    free(m);
}

Media *media_open(const void *data, size_t len, int video) {
    static int quiet;
    if (!quiet) { av_log_set_level(AV_LOG_ERROR); quiet = 1; }
    Media *m = calloc(1, sizeof *m);
    m->data = data;
    m->len = len;
    m->video = video;
    uint8_t *buf = av_malloc(65536);
    m->io = avio_alloc_context(buf, 65536, 0, m, io_read, NULL, io_seek);
    m->fmt = avformat_alloc_context();
    if (!m->io || !m->fmt) goto fail;
    m->fmt->pb = m->io;
    if (avformat_open_input(&m->fmt, NULL, NULL, NULL) < 0) { m->fmt = NULL; goto fail; }
    if (avformat_find_stream_info(m->fmt, NULL) < 0) goto fail;
    const AVCodec *codec = NULL;
    m->stream = av_find_best_stream(m->fmt, video ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (m->stream < 0 || !codec) goto fail;
    AVStream *st = m->fmt->streams[m->stream];
    m->dec = avcodec_alloc_context3(codec);
    if (!m->dec || avcodec_parameters_to_context(m->dec, st->codecpar) < 0) goto fail;
    m->dec->thread_count = video ? 0 : 1;
    if (avcodec_open2(m->dec, codec, NULL) < 0) goto fail;
    m->pkt = av_packet_alloc();
    m->frame = av_frame_alloc();
    m->time_base = av_q2d(st->time_base);
    if (video) {
        m->w = m->dec->width;
        m->h = m->dec->height;
        if (m->w <= 0 || m->h <= 0) goto fail;
    } else {
        m->rate = m->dec->sample_rate;
        if (m->rate <= 0) goto fail;
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        if (swr_alloc_set_opts2(&m->swr, &stereo, AV_SAMPLE_FMT_FLT, m->rate, &m->dec->ch_layout, m->dec->sample_fmt,
                                m->rate, 0, NULL) < 0 || swr_init(m->swr) < 0)
            goto fail;
        int64_t dur = st->duration != AV_NOPTS_VALUE ? (int64_t)(st->duration * m->time_base * m->rate)
                      : m->fmt->duration > 0 ? m->fmt->duration * m->rate / AV_TIME_BASE : 0;
        m->duration_frames = dur;
    }
    return m;
fail:
    media_close(m);
    return NULL;
}

int media_rate(const Media *m) { return m->rate; }
int64_t media_duration_frames(const Media *m) { return m->duration_frames; }
int media_width(const Media *m) { return m->w; }
int media_height(const Media *m) { return m->h; }

/* the next decoded frame of the selected stream into m->frame; 0 at the end */
static int next_frame(Media *m) {
    for (;;) {
        int r = avcodec_receive_frame(m->dec, m->frame);
        if (r == 0) return 1;
        if (r == AVERROR_EOF) return 0;
        if (r != AVERROR(EAGAIN)) return 0;
        if (m->eof) return 0;
        r = av_read_frame(m->fmt, m->pkt);
        if (r < 0) { m->eof = 1; avcodec_send_packet(m->dec, NULL); continue; }
        if (m->pkt->stream_index == m->stream) avcodec_send_packet(m->dec, m->pkt);
        av_packet_unref(m->pkt);
    }
}

int media_audio_next(Media *m, void (*emit)(void *, const float *, int64_t), void *user) {
    if (!next_frame(m)) {
        /* flush what the resampler still holds */
        int n = swr_get_out_samples(m->swr, 0);
        if (n > 0) {
            if (n > m->conv_cap) { m->conv = realloc(m->conv, (size_t)n * 2 * sizeof(float)); m->conv_cap = n; }
            uint8_t *out[1] = {(uint8_t *)m->conv};
            int got = swr_convert(m->swr, out, n, NULL, 0);
            if (got > 0) emit(user, m->conv, got);
        }
        return 0;
    }
    int n = swr_get_out_samples(m->swr, m->frame->nb_samples);
    if (n > m->conv_cap) { m->conv = realloc(m->conv, (size_t)n * 2 * sizeof(float)); m->conv_cap = n; }
    uint8_t *out[1] = {(uint8_t *)m->conv};
    int got = swr_convert(m->swr, out, n, (const uint8_t **)m->frame->extended_data, m->frame->nb_samples);
    av_frame_unref(m->frame);
    if (got > 0) emit(user, m->conv, got);
    return 1;
}

int media_video_next(Media *m, uint8_t *rgba, double *pts) {
    if (!next_frame(m)) return 0;
    AVFrame *f = m->frame;
    m->sws = sws_getCachedContext(m->sws, f->width, f->height, (enum AVPixelFormat)f->format, m->w, m->h,
                                  AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
    if (m->sws) {
        uint8_t *dst[4] = {rgba};
        int stride[4] = {m->w * 4};
        sws_scale(m->sws, (const uint8_t *const *)f->data, f->linesize, 0, f->height, dst, stride);
    }
    int64_t ts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp : f->pts;
    *pts = ts != AV_NOPTS_VALUE ? ts * m->time_base : 0;
    av_frame_unref(f);
    return 1;
}
