/* Text for the launcher and the in-game overlay: the Inter font (embedded, SIL OFL) rasterized with
 * stb_truetype, the same on every system. Strings are UTF-8. */
#include "rt.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#pragma clang diagnostic ignored "-Wunused-function"
#include "stb/stb_truetype.h"

extern const unsigned char rt_font_regular[], rt_font_semibold[], rt_font_bold[];

typedef struct { uint32_t cp; int w, h, xoff, yoff; float advance; uint8_t *bits; } Glyph;

struct RtFont {
    int weight;
    float px, scale, ascent, descent, line_gap;
    stbtt_fontinfo *info;
    Glyph *glyphs;      /* open addressing on the codepoint */
    int cap, count;
};

static stbtt_fontinfo infos[3];
static int info_ready[3];
static RtFont *fonts[64];
static int n_fonts;
static SDL_Mutex *lock;

static stbtt_fontinfo *font_info(int weight) {
    if (weight < 0 || weight > 2) weight = 0;
    if (!info_ready[weight]) {
        const unsigned char *data = weight == 0 ? rt_font_regular : weight == 1 ? rt_font_semibold : rt_font_bold;
        stbtt_InitFont(&infos[weight], data, stbtt_GetFontOffsetForIndex(data, 0));
        info_ready[weight] = 1;
    }
    return &infos[weight];
}

RtFont *rt_font_get(int weight, float px) {
    if (!lock) lock = SDL_CreateMutex();
    SDL_LockMutex(lock);
    for (int i = 0; i < n_fonts; i++)
        if (fonts[i]->weight == weight && fabsf(fonts[i]->px - px) < 0.01f) { SDL_UnlockMutex(lock); return fonts[i]; }
    RtFont *f = calloc(1, sizeof *f);
    f->weight = weight;
    f->px = px;
    f->info = font_info(weight);
    f->scale = stbtt_ScaleForMappingEmToPixels(f->info, px);   /* like a font's point size: px is the em */
    int a, d, g;
    stbtt_GetFontVMetrics(f->info, &a, &d, &g);
    f->ascent = a * f->scale;
    f->descent = -d * f->scale;
    f->line_gap = g * f->scale;
    f->cap = 256;
    f->glyphs = calloc((size_t)f->cap, sizeof *f->glyphs);
    if (n_fonts < 64) fonts[n_fonts++] = f;   /* the UI uses a handful of sizes */
    SDL_UnlockMutex(lock);
    return f;
}

float rt_font_ascent(const RtFont *f) { return f->ascent; }
float rt_font_line_height(const RtFont *f) { return f->ascent + f->descent + f->line_gap; }

static Glyph *glyph(RtFont *f, uint32_t cp) {
    if (f->count * 2 >= f->cap) {   /* grow */
        Glyph *old = f->glyphs;
        int oc = f->cap;
        f->cap *= 2;
        f->glyphs = calloc((size_t)f->cap, sizeof *f->glyphs);
        f->count = 0;
        for (int i = 0; i < oc; i++)
            if (old[i].cp) {
                unsigned h = old[i].cp * 2654435761u & (unsigned)(f->cap - 1);
                while (f->glyphs[h].cp) h = (h + 1) & (unsigned)(f->cap - 1);
                f->glyphs[h] = old[i];
                f->count++;
            }
        free(old);
    }
    unsigned h = cp * 2654435761u & (unsigned)(f->cap - 1);
    while (f->glyphs[h].cp && f->glyphs[h].cp != cp) h = (h + 1) & (unsigned)(f->cap - 1);
    Glyph *g = &f->glyphs[h];
    if (g->cp != cp) {
        g->cp = cp;
        int adv, lsb;
        stbtt_GetCodepointHMetrics(f->info, (int)cp, &adv, &lsb);
        g->advance = adv * f->scale;
        g->bits = stbtt_GetCodepointBitmap(f->info, 0, f->scale, (int)cp, &g->w, &g->h, &g->xoff, &g->yoff);
        f->count++;
    }
    return g;
}

/* next codepoint of a UTF-8 string (advances *s); 0 at the end */
uint32_t rt_utf8_next(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t c = *p;
    if (!c) return 0;
    int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    if (n > 1) c &= 0x3F >> (n - 1);
    for (int i = 1; i < n; i++) {
        if ((p[i] & 0xC0) != 0x80) { n = i; c = 0xFFFD; break; }
        c = c << 6 | (p[i] & 0x3F);
    }
    *s += n;
    return c;
}

float rt_font_text_width(RtFont *f, const char *s, int len) {
    SDL_LockMutex(lock);
    const char *end = len < 0 ? s + strlen(s) : s + len;
    float w = 0;
    uint32_t prev = 0;
    while (s < end) {
        uint32_t cp = rt_utf8_next(&s);
        if (!cp) break;
        if (prev) w += stbtt_GetCodepointKernAdvance(f->info, (int)prev, (int)cp) * f->scale;
        w += glyph(f, cp)->advance;
        prev = cp;
    }
    SDL_UnlockMutex(lock);
    return w;
}

/* Blend text into a 0x00RRGGBB buffer; (x, baseline) in pixels, clipped to the rectangle. */
void rt_font_draw(RtFont *f, const char *s, int len, uint32_t *buf, int bw, int bh, float x, float baseline,
                  uint32_t rgb, float alpha, int cx0, int cy0, int cx1, int cy1) {
    SDL_LockMutex(lock);
    if (cx0 < 0) cx0 = 0;
    if (cy0 < 0) cy0 = 0;
    if (cx1 > bw) cx1 = bw;
    if (cy1 > bh) cy1 = bh;
    const char *end = len < 0 ? s + strlen(s) : s + len;
    int cr = (int)(rgb >> 16 & 255), cg = (int)(rgb >> 8 & 255), cb = (int)(rgb & 255);
    uint32_t prev = 0;
    int by = (int)lroundf(baseline);
    while (s < end) {
        uint32_t cp = rt_utf8_next(&s);
        if (!cp) break;
        if (prev) x += stbtt_GetCodepointKernAdvance(f->info, (int)prev, (int)cp) * f->scale;
        Glyph *g = glyph(f, cp);
        int gx = (int)lroundf(x) + g->xoff, gy = by + g->yoff;
        for (int j = 0; j < g->h; j++) {
            int y = gy + j;
            if (y < cy0 || y >= cy1) continue;
            for (int i = 0; i < g->w; i++) {
                int xx = gx + i;
                if (xx < cx0 || xx >= cx1) continue;
                float a = g->bits[j * g->w + i] / 255.0f * alpha;
                if (a <= 0) continue;
                uint32_t o = buf[y * bw + xx];
                int or_ = (int)(o >> 16 & 255), og = (int)(o >> 8 & 255), ob = (int)(o & 255);
                buf[y * bw + xx] = (uint32_t)((int)(or_ + (cr - or_) * a + 0.5f) << 16 | (int)(og + (cg - og) * a + 0.5f) << 8 |
                                              (int)(ob + (cb - ob) * a + 0.5f));
            }
        }
        x += g->advance;
        prev = cp;
    }
    SDL_UnlockMutex(lock);
}

/* One glyph's coverage bitmap (for building texture atlases); NULL bits for blank glyphs. */
const uint8_t *rt_font_glyph(RtFont *f, uint32_t cp, int *w, int *h, int *xoff, int *yoff, float *advance) {
    SDL_LockMutex(lock);
    Glyph *g = glyph(f, cp);
    SDL_UnlockMutex(lock);
    *w = g->w; *h = g->h; *xoff = g->xoff; *yoff = g->yoff; *advance = g->advance;
    return g->bits;
}
