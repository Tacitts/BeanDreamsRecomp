/* Images for the launcher and window icons: PNG load/save (SDL), resampling, the game's icon taken from
 * the player's own installed copy, and a desktop shortcut to the launcher.
 * Pixels are 32-bit BGRA with straight (non-premultiplied) alpha, rows top-down. */
#include "rt.h"
#include "os.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>

RtImage32 *rt_image_new(int w, int h) {
    RtImage32 *img = calloc(1, sizeof *img + (size_t)w * h * 4);
    img->w = w;
    img->h = h;
    img->px = (uint8_t *)(img + 1);
    return img;
}

void rt_image_free(RtImage32 *img) { free(img); }

static RtImage32 *from_surface(SDL_Surface *s) {
    if (!s) return NULL;
    SDL_Surface *c = SDL_ConvertSurface(s, SDL_PIXELFORMAT_BGRA32);   /* bytes B, G, R, A */
    SDL_DestroySurface(s);
    if (!c) return NULL;
    RtImage32 *img = rt_image_new(c->w, c->h);
    for (int y = 0; y < c->h; y++)
        memcpy(img->px + (size_t)y * c->w * 4, (uint8_t *)c->pixels + (size_t)y * c->pitch, (size_t)c->w * 4);
    SDL_DestroySurface(c);
    return img;
}

RtImage32 *rt_image_load(const char *path) {
    SDL_IOStream *io = SDL_IOFromFile(path, "rb");
    return io ? from_surface(SDL_LoadPNG_IO(io, true)) : NULL;
}

RtImage32 *rt_image_load_mem(const void *data, size_t len) {
    SDL_IOStream *io = SDL_IOFromConstMem(data, len);
    return io ? from_surface(SDL_LoadPNG_IO(io, true)) : NULL;
}

int rt_image_save_png(const char *path, int w, int h, const uint8_t *bgra) {
    SDL_Surface *s = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_BGRA32, (void *)bgra, w * 4);
    if (!s) return 0;
    SDL_IOStream *io = SDL_IOFromFile(path, "wb");
    int ok = io && SDL_SavePNG_IO(s, io, true);
    SDL_DestroySurface(s);
    return ok;
}

/* Resample a source rectangle to w x h: area average when shrinking, bilinear when enlarging.
 * Works on premultiplied values internally so transparent edges don't darken. */
RtImage32 *rt_image_resample(const RtImage32 *src, float sx, float sy, float sw, float sh, int w, int h) {
    RtImage32 *out = rt_image_new(w, h);
    float kx = sw / w, ky = sh / h;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float acc[4] = {0}, wsum = 0;
            float x0 = sx + x * kx, y0 = sy + y * ky;
            if (kx > 1 || ky > 1) {           /* area average over the footprint */
                int ix0 = (int)x0, iy0 = (int)y0, ix1 = (int)(x0 + kx + 0.999f), iy1 = (int)(y0 + ky + 0.999f);
                for (int yy = iy0; yy < iy1; yy++) {
                    if (yy < 0 || yy >= src->h) continue;
                    float wy = 1;
                    if (yy < y0) wy -= y0 - yy;
                    if (yy + 1 > y0 + ky) wy -= yy + 1 - (y0 + ky);
                    for (int xx = ix0; xx < ix1; xx++) {
                        if (xx < 0 || xx >= src->w) continue;
                        float wx = 1;
                        if (xx < x0) wx -= x0 - xx;
                        if (xx + 1 > x0 + kx) wx -= xx + 1 - (x0 + kx);
                        float wgt = wx * wy;
                        if (wgt <= 0) continue;
                        const uint8_t *p = src->px + ((size_t)yy * src->w + xx) * 4;
                        float a = p[3] / 255.0f;
                        acc[0] += p[0] * a * wgt; acc[1] += p[1] * a * wgt; acc[2] += p[2] * a * wgt; acc[3] += p[3] * wgt;
                        wsum += wgt;
                    }
                }
            } else {                          /* bilinear */
                float fx = x0 + kx * 0.5f - 0.5f, fy = y0 + ky * 0.5f - 0.5f;
                int ix = (int)(fx < 0 ? fx - 1 : fx), iy = (int)(fy < 0 ? fy - 1 : fy);
                float tx = fx - ix, ty = fy - iy;
                for (int j = 0; j < 2; j++)
                    for (int i = 0; i < 2; i++) {
                        int xx = ix + i, yy = iy + j;
                        if (xx < 0) xx = 0;
                        if (yy < 0) yy = 0;
                        if (xx >= src->w) xx = src->w - 1;
                        if (yy >= src->h) yy = src->h - 1;
                        float wgt = (i ? tx : 1 - tx) * (j ? ty : 1 - ty);
                        const uint8_t *p = src->px + ((size_t)yy * src->w + xx) * 4;
                        float a = p[3] / 255.0f;
                        acc[0] += p[0] * a * wgt; acc[1] += p[1] * a * wgt; acc[2] += p[2] * a * wgt; acc[3] += p[3] * wgt;
                        wsum += wgt;
                    }
            }
            uint8_t *d = out->px + ((size_t)y * w + x) * 4;
            if (wsum <= 0 || acc[3] <= 0) { d[0] = d[1] = d[2] = d[3] = 0; continue; }
            float a = acc[3] / wsum;
            for (int c = 0; c < 3; c++) {
                float v = acc[c] / wsum / (a / 255.0f);
                d[c] = (uint8_t)(v > 255 ? 255 : v < 0 ? 0 : v + 0.5f);
            }
            d[3] = (uint8_t)(a > 255 ? 255 : a + 0.5f);
        }
    }
    return out;
}

SDL_Surface *rt_image_surface(const RtImage32 *img) {
    SDL_Surface *s = SDL_CreateSurface(img->w, img->h, SDL_PIXELFORMAT_BGRA32);
    if (!s) return NULL;
    for (int y = 0; y < img->h; y++)
        memcpy((uint8_t *)s->pixels + (size_t)y * s->pitch, img->px + (size_t)y * img->w * 4, (size_t)img->w * 4);
    return s;
}

/* ------------------------------------------------------------ the game's own icon (player's APK) */

/* game/icon.png, taken from the installed APK the first time it's needed (window icons on systems where
 * the program file can't carry one). */
int rt_game_icon_extract(void) {
    char png[OS_PATH], apk[OS_PATH];
    os_join(png, sizeof png, os_game_dir(), "icon.png", NULL);
    os_join(apk, sizeof apk, os_game_dir(), "bean-dreams.apk", NULL);
    if (os_exists(png)) return 1;
    if (!os_exists(apk)) return 0;
    rt_apk_init(apk);
    size_t len = 0;
    uint8_t *data = rt_apk_read("res/mipmap-xxxhdpi-v4/icon.png", &len);
    if (!data) data = rt_apk_read("res/mipmap-xxhdpi-v4/icon.png", &len);
    if (!data) return 0;
    int ok = os_write_file(png, data, len);
    free(data);
    return ok;
}

RtImage32 *rt_game_icon(void) {
    char png[OS_PATH];
    os_join(png, sizeof png, os_game_dir(), "icon.png", NULL);
    if (!os_exists(png) && !rt_game_icon_extract()) return NULL;
    return rt_image_load(png);
}

/* ------------------------------------------------------------ desktop shortcut */

#ifdef _WIN32
#define COBJMACROS
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>

/* "Bean Dreams.lnk" in `folder` (NULL = the desktop) that opens the launcher, with the exe's icon. */
int rt_make_shortcut(const char *folder) {
    wchar_t dir[MAX_PATH], lnk[MAX_PATH], exe[MAX_PATH], wd[MAX_PATH];
    if (folder) MultiByteToWideChar(CP_UTF8, 0, folder, -1, dir, MAX_PATH);
    else if (FAILED(SHGetFolderPathW(NULL, CSIDL_DESKTOPDIRECTORY, NULL, 0, dir))) return 0;
    swprintf(lnk, MAX_PATH, L"%ls\\Bean Dreams.lnk", dir);
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    MultiByteToWideChar(CP_UTF8, 0, os_exe_dir(), -1, wd, MAX_PATH);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    IShellLinkW *sl = NULL;
    IPersistFile *pf = NULL;
    int ok = 0;
    if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&sl))) return 0;
    IShellLinkW_SetPath(sl, exe);
    IShellLinkW_SetWorkingDirectory(sl, wd);
    IShellLinkW_SetDescription(sl, L"Bean Dreams launcher");
    if (SUCCEEDED(IShellLinkW_QueryInterface(sl, &IID_IPersistFile, (void **)&pf))) {
        ok = SUCCEEDED(IPersistFile_Save(pf, lnk, TRUE));
        IPersistFile_Release(pf);
    }
    IShellLinkW_Release(sl);
    return ok;
}
#elif defined(__APPLE__)
int rt_make_shortcut(const char *folder) { (void)folder; return 0; }   /* macOS: the .app is the shortcut */
#else
/* Linux: "bean-dreams-recomp.desktop" in `folder` (NULL = ~/.local/share/applications, the applications
 * menu) that opens the launcher, with the game's icon from the player's APK. */
int rt_make_shortcut(const char *folder) {
    char dir[OS_PATH], path[OS_PATH], icon[OS_PATH];
    if (folder) snprintf(dir, sizeof dir, "%s", folder);
    else {
        const char *data = SDL_getenv("XDG_DATA_HOME"), *home = SDL_getenv("HOME");
        if (data && *data) os_join(dir, sizeof dir, data, "applications", NULL);
        else if (home) os_join(dir, sizeof dir, home, ".local", "share", "applications", NULL);
        else return 0;
    }
    os_mkdir(dir);
    os_join(path, sizeof path, dir, "bean-dreams-recomp.desktop", NULL);
    os_join(icon, sizeof icon, os_game_dir(), "icon.png", NULL);
    char text[4 * OS_PATH];
    int n = snprintf(text, sizeof text,
                     "[Desktop Entry]\nType=Application\nName=Bean Dreams\nComment=Bean Dreams launcher\n"
                     "Exec=\"%s\"\nPath=%s\nIcon=%s\nTerminal=false\nCategories=Game;\n",
                     os_exe_path(), os_exe_dir(), icon);
    return n > 0 && os_write_file(path, text, (size_t)n);
}
#endif
