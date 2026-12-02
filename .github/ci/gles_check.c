/* CI check for macOS: SDL3 + ANGLE give an OpenGL ES 2.0 context, the way runtime/src/main.c asks for one.
 * Usage: gles_check DIR   (DIR holds libEGL.dylib and libGLESv2.dylib). Exit code 0 when a context works. */
#include <SDL3/SDL.h>
#include <stdio.h>

int main(int argc, char **argv) {
    char egl[1024], gles[1024];
    const char *dir = argc > 1 ? argv[1] : ".";
    snprintf(egl, sizeof egl, "%s/libEGL.dylib", dir);
    snprintf(gles, sizeof gles, "%s/libGLESv2.dylib", dir);
    SDL_SetHint(SDL_HINT_OPENGL_ES_DRIVER, "1");
    SDL_SetHint(SDL_HINT_EGL_LIBRARY, egl);
    SDL_SetHint(SDL_HINT_OPENGL_LIBRARY, gles);
    if (!SDL_Init(SDL_INIT_VIDEO)) { printf("SDL_Init: %s\n", SDL_GetError()); return 1; }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    SDL_Window *w = SDL_CreateWindow("gles check", 640, 360, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!w) { printf("SDL_CreateWindow: %s\n", SDL_GetError()); return 1; }
    SDL_GLContext ctx = SDL_GL_CreateContext(w);
    if (!ctx) { printf("SDL_GL_CreateContext: %s\n", SDL_GetError()); return 1; }
    typedef const char *(*getstr)(unsigned);
    typedef void (*clearcolor)(float, float, float, float);
    typedef void (*clear)(unsigned);
    typedef unsigned (*geterror)(void);
    getstr gs = (getstr)SDL_GL_GetProcAddress("glGetString");
    printf("GL: %s | %s | %s\n", gs(0x1F00), gs(0x1F01), gs(0x1F02));
    ((clearcolor)SDL_GL_GetProcAddress("glClearColor"))(0.2f, 0.4f, 0.6f, 1);
    ((clear)SDL_GL_GetProcAddress("glClear"))(0x4000);
    SDL_GL_SwapWindow(w);
    unsigned err = ((geterror)SDL_GL_GetProcAddress("glGetError"))();
    printf("glGetError after a clear: %#x\n", err);
    SDL_GL_DestroyContext(ctx);
    SDL_DestroyWindow(w);
    SDL_Quit();
    return err != 0;
}
