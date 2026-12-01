/* Images for the launcher and window icons: PNG load/save (WIC), resampling, HICON / .ico, the game's
 * icon and title art taken from the player's own installed copy, and a desktop shortcut.
 * Pixels are 32-bit BGRA with straight (non-premultiplied) alpha, rows top-down. */
#define COBJMACROS
#define UNICODE
#define _UNICODE
#define WINVER 0x0A00
#define _WIN32_WINNT 0x0A00
#include "rt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <wincodec.h>
#include <shlobj.h>
#include <shobjidl.h>

static IWICImagingFactory *wic(void) {
    static IWICImagingFactory *fac;
    if (!fac) {
        CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
        if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
                                    (void **)&fac)))
            fac = NULL;
    }
    return fac;
}

static RtImage32 *decode(IWICBitmapDecoder *dec) {
    RtImage32 *img = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICFormatConverter *conv = NULL;
    if (FAILED(IWICBitmapDecoder_GetFrame(dec, 0, &frame))) goto done;
    if (FAILED(IWICImagingFactory_CreateFormatConverter(wic(), &conv))) goto done;
    if (FAILED(IWICFormatConverter_Initialize(conv, (IWICBitmapSource *)frame, &GUID_WICPixelFormat32bppBGRA,
                                              WICBitmapDitherTypeNone, NULL, 0, WICBitmapPaletteTypeCustom)))
        goto done;
    UINT w, h;
    IWICFormatConverter_GetSize(conv, &w, &h);
    img = rt_image_new((int)w, (int)h);
    if (FAILED(IWICFormatConverter_CopyPixels(conv, NULL, w * 4, w * h * 4, img->px))) { rt_image_free(img); img = NULL; }
done:
    if (conv) IWICFormatConverter_Release(conv);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    return img;
}

RtImage32 *rt_image_new(int w, int h) {
    RtImage32 *img = calloc(1, sizeof *img + (size_t)w * h * 4);
    img->w = w;
    img->h = h;
    img->px = (uint8_t *)(img + 1);
    return img;
}

void rt_image_free(RtImage32 *img) { free(img); }

RtImage32 *rt_image_load(const wchar_t *path) {
    if (!wic()) return NULL;
    IWICBitmapDecoder *dec = NULL;
    if (FAILED(IWICImagingFactory_CreateDecoderFromFilename(wic(), path, NULL, GENERIC_READ,
                                                            WICDecodeMetadataCacheOnDemand, &dec)))
        return NULL;
    RtImage32 *img = decode(dec);
    IWICBitmapDecoder_Release(dec);
    return img;
}

RtImage32 *rt_image_load_mem(const void *data, size_t len) {
    if (!wic()) return NULL;
    IWICStream *st = NULL;
    IWICBitmapDecoder *dec = NULL;
    RtImage32 *img = NULL;
    if (FAILED(IWICImagingFactory_CreateStream(wic(), &st))) return NULL;
    if (SUCCEEDED(IWICStream_InitializeFromMemory(st, (BYTE *)data, (DWORD)len)) &&
        SUCCEEDED(IWICImagingFactory_CreateDecoderFromStream(wic(), (IStream *)st, NULL, WICDecodeMetadataCacheOnDemand, &dec))) {
        img = decode(dec);
        IWICBitmapDecoder_Release(dec);
    }
    IWICStream_Release(st);
    return img;
}

int rt_image_save_png(const wchar_t *path, int w, int h, const uint8_t *bgra) {
    if (!wic()) return 0;
    IWICStream *stream = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    int ok = 0;
    if (FAILED(IWICImagingFactory_CreateStream(wic(), &stream))) goto done;
    if (FAILED(IWICStream_InitializeFromFilename(stream, path, GENERIC_WRITE))) goto done;
    if (FAILED(IWICImagingFactory_CreateEncoder(wic(), &GUID_ContainerFormatPng, NULL, &enc))) goto done;
    if (FAILED(IWICBitmapEncoder_Initialize(enc, (IStream *)stream, WICBitmapEncoderNoCache))) goto done;
    if (FAILED(IWICBitmapEncoder_CreateNewFrame(enc, &frame, NULL))) goto done;
    IWICBitmapFrameEncode_Initialize(frame, NULL);
    IWICBitmapFrameEncode_SetSize(frame, (UINT)w, (UINT)h);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    IWICBitmapFrameEncode_SetPixelFormat(frame, &fmt);
    if (FAILED(IWICBitmapFrameEncode_WritePixels(frame, (UINT)h, (UINT)w * 4, (UINT)w * h * 4, (BYTE *)bgra))) goto done;
    IWICBitmapFrameEncode_Commit(frame);
    ok = SUCCEEDED(IWICBitmapEncoder_Commit(enc));
done:
    if (frame) IWICBitmapFrameEncode_Release(frame);
    if (enc) IWICBitmapEncoder_Release(enc);
    if (stream) IWICStream_Release(stream);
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

void *rt_image_icon(const RtImage32 *img, int size) {
    RtImage32 *s = rt_image_resample(img, 0, 0, (float)img->w, (float)img->h, size, size);
    BITMAPV5HEADER bi = {0};
    bi.bV5Size = sizeof bi;
    bi.bV5Width = size;
    bi.bV5Height = -size;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000; bi.bV5GreenMask = 0x0000FF00; bi.bV5BlueMask = 0x000000FF; bi.bV5AlphaMask = 0xFF000000;
    void *bits;
    HDC dc = GetDC(NULL);
    HBITMAP color = CreateDIBSection(dc, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
    ReleaseDC(NULL, dc);
    memcpy(bits, s->px, (size_t)size * size * 4);
    HBITMAP mask = CreateBitmap(size, size, 1, 1, NULL);
    ICONINFO ii = {TRUE, 0, 0, mask, color};
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(color);
    DeleteObject(mask);
    rt_image_free(s);
    return icon;
}

/* ------------------------------------------------------------ the game's own icon (player's APK) */

/* game\icon.png and game\icon.ico, taken from the installed APK the first time they're needed. */
int rt_game_icon_extract(void) {
    wchar_t png[MAX_PATH], ico[MAX_PATH], apk[MAX_PATH];
    swprintf(png, MAX_PATH, L"%ls\\icon.png", rt_game_dir());
    swprintf(ico, MAX_PATH, L"%ls\\icon.ico", rt_game_dir());
    swprintf(apk, MAX_PATH, L"%ls\\bean-dreams.apk", rt_game_dir());
    if (GetFileAttributesW(png) != INVALID_FILE_ATTRIBUTES && GetFileAttributesW(ico) != INVALID_FILE_ATTRIBUTES) return 1;
    if (GetFileAttributesW(apk) == INVALID_FILE_ATTRIBUTES) return 0;
    char apk8[1024];
    WideCharToMultiByte(CP_UTF8, 0, apk, -1, apk8, sizeof apk8, NULL, NULL);
    rt_apk_init(apk8);
    size_t len = 0;
    uint8_t *data = rt_apk_read("res/mipmap-xxxhdpi-v4/icon.png", &len);
    if (!data) data = rt_apk_read("res/mipmap-xxhdpi-v4/icon.png", &len);
    if (!data) return 0;
    RtImage32 *img = rt_image_load_mem(data, len);
    int ok = 0;
    if (img) {
        FILE *f = _wfopen(png, L"wb");
        if (f) { fwrite(data, 1, len, f); fclose(f); }
        /* .ico with classic 32-bit images at the standard sizes (readable by everything) */
        static const int sizes[] = {16, 24, 32, 48, 64, 128, 256};
        enum { N = sizeof sizes / sizeof *sizes };
        f = _wfopen(ico, L"wb");
        if (f) {
            uint8_t dir[6 + 16 * N] = {0, 0, 1, 0, N, 0};
            uint32_t offset = sizeof dir;
            RtImage32 *frames[N];
            for (int i = 0; i < N; i++) {
                int s = sizes[i];
                frames[i] = rt_image_resample(img, 0, 0, (float)img->w, (float)img->h, s, s);
                uint32_t bytes = 40 + (uint32_t)s * s * 4 + (uint32_t)((s + 31) / 32 * 4) * s;   /* header, pixels, AND mask */
                uint8_t *e = dir + 6 + 16 * i;
                e[0] = (uint8_t)(s >= 256 ? 0 : s);
                e[1] = (uint8_t)(s >= 256 ? 0 : s);
                e[4] = 1; e[6] = 32;
                memcpy(e + 8, &bytes, 4);
                memcpy(e + 12, &offset, 4);
                offset += bytes;
            }
            fwrite(dir, 1, sizeof dir, f);
            for (int i = 0; i < N; i++) {
                int s = sizes[i];
                BITMAPINFOHEADER bh = {sizeof bh, s, s * 2, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
                fwrite(&bh, 1, sizeof bh, f);
                for (int y = s - 1; y >= 0; y--) fwrite(frames[i]->px + (size_t)y * s * 4, 1, (size_t)s * 4, f);   /* bottom-up */
                size_t mask = (size_t)((s + 31) / 32 * 4) * s;
                uint8_t *zero = calloc(1, mask);
                fwrite(zero, 1, mask, f);
                free(zero);
                rt_image_free(frames[i]);
            }
            fclose(f);
            ok = 1;
        }
        rt_image_free(img);
    }
    free(data);
    return ok;
}

RtImage32 *rt_game_icon(void) {
    wchar_t png[MAX_PATH];
    swprintf(png, MAX_PATH, L"%ls\\icon.png", rt_game_dir());
    if (GetFileAttributesW(png) == INVALID_FILE_ATTRIBUTES && !rt_game_icon_extract()) return NULL;
    return rt_image_load(png);
}

/* ------------------------------------------------------------ desktop shortcut */

int rt_make_shortcut(const wchar_t *folder) {
    wchar_t dir[MAX_PATH], lnk[MAX_PATH], exe[MAX_PATH], ico[MAX_PATH];
    if (folder) wcscpy(dir, folder);
    else if (FAILED(SHGetFolderPathW(NULL, CSIDL_DESKTOPDIRECTORY, NULL, 0, dir))) return 0;
    swprintf(lnk, MAX_PATH, L"%ls\\Bean Dreams.lnk", dir);
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    rt_game_icon_extract();
    swprintf(ico, MAX_PATH, L"%ls\\icon.ico", rt_game_dir());
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    IShellLinkW *sl = NULL;
    IPersistFile *pf = NULL;
    int ok = 0;
    if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&sl))) return 0;
    IShellLinkW_SetPath(sl, exe);
    IShellLinkW_SetArguments(sl, L"--play");
    IShellLinkW_SetWorkingDirectory(sl, rt_exe_dir());
    IShellLinkW_SetDescription(sl, L"Play Bean Dreams");
    if (GetFileAttributesW(ico) != INVALID_FILE_ATTRIBUTES) IShellLinkW_SetIconLocation(sl, ico, 0);
    if (SUCCEEDED(IShellLinkW_QueryInterface(sl, &IID_IPersistFile, (void **)&pf))) {
        ok = SUCCEEDED(IPersistFile_Save(pf, lnk, TRUE));
        IPersistFile_Release(pf);
    }
    IShellLinkW_Release(sl);
    return ok;
}
