/* Placeholder OpenGL ES 2 calls used until milestone 4 (ANGLE + a real window).
 * They return plausible values so renderer start-up code can run; everything else is a no-op
 * (see the generated weak stubs, which log the first call of each function). */
#include "rt.h"

#include <string.h>

static uint32_t next_id = 1;

void stub_glGetError(CPU *c) { RET(0); }
void stub_glGetString(CPU *c) {
    static const char vendor[] = "Bean Dreams Recomp", renderer[] = "Stub renderer",
                      version[] = "OpenGL ES 2.0 stub", sl[] = "OpenGL ES GLSL ES 1.00", ext[] = "";
    switch ((uint32_t)ARG(0)) {
    case 0x1F00: RET(vendor); break;
    case 0x1F01: RET(renderer); break;
    case 0x1F02: RET(version); break;
    case 0x8B8C: RET(sl); break;
    default: RET(ext); break;
    }
}
void stub_glGetIntegerv(CPU *c) {
    int32_t *out = PTR(ARG(1));
    switch ((uint32_t)ARG(0)) {
    case 0x0D33: *out = 4096; break;              /* GL_MAX_TEXTURE_SIZE */
    case 0x8869: *out = 16; break;                /* GL_MAX_VERTEX_ATTRIBS */
    case 0x8872: case 0x8B4D: *out = 16; break;   /* texture image units */
    case 0x8CA6: *out = 0; break;                 /* GL_FRAMEBUFFER_BINDING */
    case 0x0BA2: out[0] = out[1] = 0; out[2] = 1280; out[3] = 720; break;  /* GL_VIEWPORT */
    default: *out = 0; break;
    }
}
#define GEN(name) void stub_##name(CPU *c) { uint32_t *ids = PTR(ARG(1)); for (uint64_t i = 0; i < ARG(0); i++) ids[i] = next_id++; }
GEN(glGenTextures)
GEN(glGenBuffers)
GEN(glGenFramebuffers)
GEN(glGenRenderbuffers)
void stub_glCreateShader(CPU *c) { RET(next_id++); }
void stub_glCreateProgram(CPU *c) { RET(next_id++); }
void stub_glGetShaderiv(CPU *c) { *(int32_t *)PTR(ARG(2)) = (uint32_t)ARG(1) == 0x8B81 ? 1 : 0; }   /* COMPILE_STATUS */
void stub_glGetProgramiv(CPU *c) { *(int32_t *)PTR(ARG(2)) = (uint32_t)ARG(1) == 0x8B82 ? 1 : 0; }  /* LINK_STATUS */
void stub_glCheckFramebufferStatus(CPU *c) { RET(0x8CD5); }  /* GL_FRAMEBUFFER_COMPLETE */
void stub_glGetUniformLocation(CPU *c) { RET(1); }
void stub_glGetAttribLocation(CPU *c) { RET(0); }
