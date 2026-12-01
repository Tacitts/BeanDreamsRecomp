/* Overlay renderer: draws on top of (or instead of) the game's frame with its own GL objects,
 * saving and restoring every piece of GL state it touches so the game is unaffected.
 * Used by video playback, the speedrun timer / on-screen messages and render scaling.
 * Text uses a glyph atlas rendered at start-up with a Windows font (no font files shipped). */
#include "rt.h"

#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <SDL3/SDL.h>

typedef unsigned GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef unsigned char GLboolean;
typedef float GLfloat;

#define GL_FUNCS(X) \
    X(GLuint, CreateShader, (GLenum)) X(void, ShaderSource, (GLuint, GLsizei, const char *const *, const GLint *)) \
    X(void, CompileShader, (GLuint)) X(void, GetShaderiv, (GLuint, GLenum, GLint *)) \
    X(GLuint, CreateProgram, (void)) X(void, AttachShader, (GLuint, GLuint)) \
    X(void, BindAttribLocation, (GLuint, GLuint, const char *)) X(void, LinkProgram, (GLuint)) \
    X(GLint, GetUniformLocation, (GLuint, const char *)) X(void, UseProgram, (GLuint)) \
    X(void, Uniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat)) X(void, Uniform1i, (GLint, GLint)) \
    X(void, GenTextures, (GLsizei, GLuint *)) X(void, DeleteTextures, (GLsizei, const GLuint *)) \
    X(void, BindTexture, (GLenum, GLuint)) \
    X(void, TexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
    X(void, TexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *)) \
    X(void, TexParameteri, (GLenum, GLenum, GLint)) X(void, ActiveTexture, (GLenum)) \
    X(void, BindBuffer, (GLenum, GLuint)) \
    X(void, VertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) \
    X(void, EnableVertexAttribArray, (GLuint)) X(void, DisableVertexAttribArray, (GLuint)) \
    X(void, GetVertexAttribiv, (GLuint, GLenum, GLint *)) X(void, GetVertexAttribPointerv, (GLuint, GLenum, void **)) \
    X(void, DrawArrays, (GLenum, GLint, GLsizei)) X(void, Viewport, (GLint, GLint, GLsizei, GLsizei)) \
    X(void, Scissor, (GLint, GLint, GLsizei, GLsizei)) \
    X(void, Enable, (GLenum)) X(void, Disable, (GLenum)) X(GLboolean, IsEnabled, (GLenum)) \
    X(void, BlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum)) X(void, GetIntegerv, (GLenum, GLint *)) \
    X(void, GetBooleanv, (GLenum, GLboolean *)) X(void, ColorMask, (GLboolean, GLboolean, GLboolean, GLboolean)) \
    X(void, DepthMask, (GLboolean)) X(void, PixelStorei, (GLenum, GLint)) \
    X(void, GenFramebuffers, (GLsizei, GLuint *)) X(void, BindFramebuffer, (GLenum, GLuint)) \
    X(void, FramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint)) \
    X(void, GenRenderbuffers, (GLsizei, GLuint *)) X(void, BindRenderbuffer, (GLenum, GLuint)) \
    X(void, RenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei)) \
    X(void, FramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint)) \
    X(void, DeleteFramebuffers, (GLsizei, const GLuint *)) X(void, DeleteRenderbuffers, (GLsizei, const GLuint *)) \
    X(GLenum, CheckFramebufferStatus, (GLenum)) X(void, Clear, (GLbitfield)) \
    X(void, ClearColor, (GLfloat, GLfloat, GLfloat, GLfloat)) X(void, ReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))

#define DECL(ret, name, args) static ret (*gl##name) args;
GL_FUNCS(DECL)

static int ready;
static GLuint prog, white_tex, font_tex;
static GLint u_tex, u_color;
static int font_w, font_h, cell_w, cell_h, glyph_adv[96];
#define GLYPH_PAD 6   /* empty border around each glyph cell so neighbours never bleed in */

int rt_overlay_ready(void) { return ready; }

/* ------------------------------------------------------------ GL state save / restore */

typedef struct {
    GLint program, array_buf, elem_buf, active_tex, tex2d, fb, viewport[4], scissor[4];
    GLint blend_src_rgb, blend_dst_rgb, blend_src_a, blend_dst_a, unpack_align, pack_align;
    GLboolean blend, depth, scissor_test, cull, stencil, color_mask[4], depth_mask;
    struct { GLint enabled, size, type, norm, stride, buf; void *ptr; } attr[2];
} GLState;

static void save(GLState *s) {
    glGetIntegerv(0x8B8D, &s->program);          /* GL_CURRENT_PROGRAM */
    glGetIntegerv(0x8894, &s->array_buf);        /* GL_ARRAY_BUFFER_BINDING */
    glGetIntegerv(0x8895, &s->elem_buf);         /* GL_ELEMENT_ARRAY_BUFFER_BINDING */
    glGetIntegerv(0x84E0, &s->active_tex);       /* GL_ACTIVE_TEXTURE */
    glActiveTexture(0x84C0);
    glGetIntegerv(0x8069, &s->tex2d);            /* GL_TEXTURE_BINDING_2D (unit 0) */
    glGetIntegerv(0x8CA6, &s->fb);               /* GL_FRAMEBUFFER_BINDING */
    glGetIntegerv(0x0BA2, s->viewport);
    glGetIntegerv(0x0C10, s->scissor);
    glGetIntegerv(0x80C9, &s->blend_src_rgb); glGetIntegerv(0x80C8, &s->blend_dst_rgb);
    glGetIntegerv(0x80CB, &s->blend_src_a);   glGetIntegerv(0x80CA, &s->blend_dst_a);
    /* the game caches its pixel-store settings: changing them behind its back shears texture uploads */
    glGetIntegerv(0x0CF5, &s->unpack_align);  glGetIntegerv(0x0D05, &s->pack_align);
    s->blend = glIsEnabled(0x0BE2); s->depth = glIsEnabled(0x0B71); s->scissor_test = glIsEnabled(0x0C11);
    s->cull = glIsEnabled(0x0B44); s->stencil = glIsEnabled(0x0B90);
    glGetBooleanv(0x0C23, s->color_mask);        /* GL_COLOR_WRITEMASK */
    glGetBooleanv(0x0B72, &s->depth_mask);       /* GL_DEPTH_WRITEMASK */
    for (int i = 0; i < 2; i++) {
        glGetVertexAttribiv(i, 0x8622, &s->attr[i].enabled);
        glGetVertexAttribiv(i, 0x8623, &s->attr[i].size);
        glGetVertexAttribiv(i, 0x8625, &s->attr[i].type);
        glGetVertexAttribiv(i, 0x886A, &s->attr[i].norm);
        glGetVertexAttribiv(i, 0x8624, &s->attr[i].stride);
        glGetVertexAttribiv(i, 0x889F, &s->attr[i].buf);
        glGetVertexAttribPointerv(i, 0x8645, &s->attr[i].ptr);
    }
}

static void set_flag(GLenum cap, GLboolean on) { if (on) glEnable(cap); else glDisable(cap); }

static void restore(const GLState *s) {
    for (int i = 0; i < 2; i++) {
        glBindBuffer(0x8892, (GLuint)s->attr[i].buf);
        glVertexAttribPointer(i, s->attr[i].size, (GLenum)s->attr[i].type, (GLboolean)s->attr[i].norm, s->attr[i].stride, s->attr[i].ptr);
        if (s->attr[i].enabled) glEnableVertexAttribArray(i); else glDisableVertexAttribArray(i);
    }
    glUseProgram((GLuint)s->program);
    glBindBuffer(0x8892, (GLuint)s->array_buf);
    glBindBuffer(0x8893, (GLuint)s->elem_buf);
    glActiveTexture(0x84C0);
    glBindTexture(0x0DE1, (GLuint)s->tex2d);
    glActiveTexture((GLenum)s->active_tex);
    glBindFramebuffer(0x8D40, (GLuint)s->fb);
    glViewport(s->viewport[0], s->viewport[1], s->viewport[2], s->viewport[3]);
    glScissor(s->scissor[0], s->scissor[1], s->scissor[2], s->scissor[3]);
    glBlendFuncSeparate((GLenum)s->blend_src_rgb, (GLenum)s->blend_dst_rgb, (GLenum)s->blend_src_a, (GLenum)s->blend_dst_a);
    set_flag(0x0BE2, s->blend); set_flag(0x0B71, s->depth); set_flag(0x0C11, s->scissor_test);
    set_flag(0x0B44, s->cull); set_flag(0x0B90, s->stencil);
    glColorMask(s->color_mask[0], s->color_mask[1], s->color_mask[2], s->color_mask[3]);
    glDepthMask(s->depth_mask);
    glPixelStorei(0x0CF5, s->unpack_align);
    glPixelStorei(0x0D05, s->pack_align);
}

/* ------------------------------------------------------------ setup */

static GLuint compile(GLenum type, const char *src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, 0x8B81, &ok);
    if (!ok) rt_log("overlay: shader compile failed");
    return sh;
}

static GLuint make_texture(int w, int h, const void *rgba, int nearest) {
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(0x0DE1, t);
    glPixelStorei(0x0CF5, 4);  /* GL_UNPACK_ALIGNMENT */
    glTexImage2D(0x0DE1, 0, 0x1908, w, h, 0, 0x1908, 0x1401, rgba);
    glTexParameteri(0x0DE1, 0x2801, nearest ? 0x2600 : 0x2601);   /* MIN_FILTER */
    glTexParameteri(0x0DE1, 0x2800, nearest ? 0x2600 : 0x2601);   /* MAG_FILTER */
    glTexParameteri(0x0DE1, 0x2802, 0x812F);                       /* WRAP_S = CLAMP_TO_EDGE */
    glTexParameteri(0x0DE1, 0x2803, 0x812F);
    return t;
}

/* Render ASCII 32..127 with a Windows font into an RGBA atlas (white glyphs, coverage in alpha). */
static void build_font(void) {
    cell_w = 32 + 2 * GLYPH_PAD; cell_h = 40 + 2 * GLYPH_PAD;
    font_w = cell_w * 16; font_h = cell_h * 6;
    HDC dc = CreateCompatibleDC(NULL);
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = font_w; bi.bmiHeader.biHeight = -font_h;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    uint32_t *px;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
    SelectObject(dc, bmp);
    HFONT f = CreateFontW(-28, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    SelectObject(dc, f);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    memset(px, 0, (size_t)font_w * font_h * 4);
    for (int ch = 32; ch < 128; ch++) {
        int i = ch - 32;
        wchar_t s[2] = {(wchar_t)ch, 0};
        RECT cell = {(i % 16) * cell_w, (i / 16) * cell_h, (i % 16 + 1) * cell_w, (i / 16 + 1) * cell_h};
        ExtTextOutW(dc, cell.left + GLYPH_PAD, cell.top + GLYPH_PAD, ETO_CLIPPED, &cell, s, 1, NULL);
        SIZE sz;
        GetTextExtentPoint32W(dc, s, 1, &sz);
        glyph_adv[i] = sz.cx;
    }
    GdiFlush();
    uint8_t *rgba = malloc((size_t)font_w * font_h * 4);
    for (int i = 0; i < font_w * font_h; i++) {
        uint32_t p = px[i];
        uint8_t a = (uint8_t)((((p >> 16) & 255) + ((p >> 8) & 255) + (p & 255)) / 3);
        rgba[i * 4] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = 255;
        rgba[i * 4 + 3] = a;
    }
    font_tex = make_texture(font_w, font_h, rgba, 0);
    free(rgba);
    DeleteObject(f);
    DeleteObject(bmp);
    DeleteDC(dc);
}

void rt_overlay_init(void *(*load)(const char *)) {
#define LOAD(ret, name, args) gl##name = (ret (*) args)load("gl" #name); if (!gl##name) { rt_log("overlay: gl" #name " missing"); return; }
    GL_FUNCS(LOAD)
#undef LOAD
    GLState st;
    save(&st);
    static const char *vs =
        "attribute vec2 a_pos; attribute vec2 a_uv; varying vec2 v_uv;\n"
        "void main() { v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
    static const char *fs =
        "precision mediump float; uniform sampler2D u_tex; uniform vec4 u_color; varying vec2 v_uv;\n"
        "void main() { gl_FragColor = texture2D(u_tex, v_uv) * u_color; }\n";
    prog = glCreateProgram();
    glAttachShader(prog, compile(0x8B31, vs));
    glAttachShader(prog, compile(0x8B30, fs));
    glBindAttribLocation(prog, 0, "a_pos");
    glBindAttribLocation(prog, 1, "a_uv");
    glLinkProgram(prog);
    u_tex = glGetUniformLocation(prog, "u_tex");
    u_color = glGetUniformLocation(prog, "u_color");
    static const uint8_t white[4] = {255, 255, 255, 255};
    white_tex = make_texture(1, 1, white, 1);
    build_font();
    restore(&st);
    ready = 1;
}

/* ------------------------------------------------------------ drawing (between begin/end) */

static GLState saved;
static int vw, vh;

void rt_overlay_begin(int w, int h) {
    save(&saved);
    vw = w; vh = h;
    glBindFramebuffer(0x8D40, 0);
    glViewport(0, 0, w, h);
    glDisable(0x0B71); glDisable(0x0C11); glDisable(0x0B44); glDisable(0x0B90);
    glEnable(0x0BE2);
    glBlendFuncSeparate(0x0302, 0x0303, 1, 0x0303);   /* SRC_ALPHA, ONE_MINUS_SRC_ALPHA */
    glColorMask(1, 1, 1, 1);
    glUseProgram(prog);
    glUniform1i(u_tex, 0);
    glActiveTexture(0x84C0);
    glBindBuffer(0x8892, 0);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
}

void rt_overlay_end(void) { restore(&saved); }

/* Textured rectangle in window pixels (top-left origin), uv rectangle u0,v0 - u1,v1. */
void rt_overlay_quad(unsigned tex, float x, float y, float w, float h, float u0, float v0, float u1, float v1,
                     float r, float g, float b, float a) {
    float x0 = x / vw * 2 - 1, x1 = (x + w) / vw * 2 - 1, y0 = 1 - y / vh * 2, y1 = 1 - (y + h) / vh * 2;
    float pos[] = {x0, y0, x1, y0, x0, y1, x1, y1};
    float uv[] = {u0, v0, u1, v0, u0, v1, u1, v1};
    glBindTexture(0x0DE1, tex ? tex : white_tex);
    glUniform4f(u_color, r, g, b, a);
    glVertexAttribPointer(0, 2, 0x1406, 0, 0, pos);
    glVertexAttribPointer(1, 2, 0x1406, 0, 0, uv);
    glDrawArrays(5, 0, 4);  /* GL_TRIANGLE_STRIP */
}

void rt_overlay_rect(float x, float y, float w, float h, float r, float g, float b, float a) {
    rt_overlay_quad(0, x, y, w, h, 0, 0, 1, 1, r, g, b, a);
}

float rt_overlay_text_width(const char *s, float scale) {
    float w = 0;
    for (; *s; s++) {
        int c = (unsigned char)*s;
        w += (c >= 32 && c < 128 ? glyph_adv[c - 32] : glyph_adv[0]) * scale;
    }
    return w;
}

void rt_overlay_text(const char *s, float x, float y, float scale, float r, float g, float b, float a) {
    for (; *s; s++) {
        int c = (unsigned char)*s;
        if (c < 32 || c >= 128) c = '?';
        int i = c - 32;
        float u0 = (float)((i % 16) * cell_w) / font_w, v0 = (float)((i / 16) * cell_h) / font_h;
        float u1 = u0 + (float)cell_w / font_w, v1 = v0 + (float)cell_h / font_h;
        rt_overlay_quad(font_tex, x - GLYPH_PAD * scale + 1.5f * scale, y - GLYPH_PAD * scale + 1.5f * scale, cell_w * scale, cell_h * scale,
                        u0, v0, u1, v1, 0, 0, 0, a * 0.7f);                 /* shadow */
        rt_overlay_quad(font_tex, x - GLYPH_PAD * scale, y - GLYPH_PAD * scale, cell_w * scale, cell_h * scale, u0, v0, u1, v1, r, g, b, a);
        x += glyph_adv[i] * scale;
    }
}

/* Texture helpers for other modules (video frames, render scaling). */
unsigned rt_overlay_texture(int w, int h, const void *rgba, int nearest) {
    GLState st; save(&st);
    GLuint t = make_texture(w, h, rgba, nearest);
    restore(&st);
    return t;
}

void rt_overlay_texture_update(unsigned tex, int w, int h, const void *rgba) {
    GLState st; save(&st);
    glBindTexture(0x0DE1, tex);
    glPixelStorei(0x0CF5, 4);
    glTexSubImage2D(0x0DE1, 0, 0, 0, w, h, 0x1908, 0x1401, rgba);
    restore(&st);
}

void rt_overlay_texture_free(unsigned tex) { GLuint t = tex; glDeleteTextures(1, &t); }

void rt_overlay_texture_filter(unsigned tex, int nearest) {
    GLState st; save(&st);
    glBindTexture(0x0DE1, tex);
    glTexParameteri(0x0DE1, 0x2801, nearest ? 0x2600 : 0x2601);
    glTexParameteri(0x0DE1, 0x2800, nearest ? 0x2600 : 0x2601);
    restore(&st);
}

/* Offscreen render target (color texture + depth/stencil) for render scaling. */
int rt_overlay_target(int w, int h, unsigned *fb_out, unsigned *tex_out, unsigned *rb_out) {
    GLState st; save(&st);
    GLuint fb, tex, rb;
    tex = make_texture(w, h, NULL, 0);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(0x8D41, rb);
    glRenderbufferStorage(0x8D41, 0x88F0, w, h);                         /* DEPTH24_STENCIL8 */
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(0x8D40, fb);
    glFramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, tex, 0);
    glFramebufferRenderbuffer(0x8D40, 0x8D00, 0x8D41, rb);               /* DEPTH_ATTACHMENT */
    glFramebufferRenderbuffer(0x8D40, 0x8D20, 0x8D41, rb);               /* STENCIL_ATTACHMENT */
    GLenum status = glCheckFramebufferStatus(0x8D40);
    restore(&st);
    *fb_out = fb; *tex_out = tex; *rb_out = rb;
    if (status != 0x8CD5) { rt_log("overlay: offscreen target incomplete (%#x)", status); return 0; }
    return 1;
}

void rt_overlay_target_free(unsigned fb, unsigned tex, unsigned rb) {
    GLuint f = fb, t = tex, r = rb;
    glDeleteFramebuffers(1, &f); glDeleteTextures(1, &t); glDeleteRenderbuffers(1, &r);
}

void rt_overlay_clear(float r, float g, float b) {
    glClearColor(r, g, b, 1);
    glClear(0x4000);
}

/* Read the window's back buffer (RGBA, bottom-up rows). */
void rt_overlay_read_pixels(int w, int h, void *out) { rt_overlay_read_fb(0, w, h, out); }

void rt_overlay_bind_fb(unsigned fb) { glBindFramebuffer(0x8D40, fb); }

void rt_overlay_read_fb(unsigned fb, int w, int h, void *out) {
    GLState st; save(&st);
    glBindFramebuffer(0x8D40, fb);
    glPixelStorei(0x0D05, 4);   /* GL_PACK_ALIGNMENT */
    glReadPixels(0, 0, w, h, 0x1908, 0x1401, out);
    restore(&st);
}
