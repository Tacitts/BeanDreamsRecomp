/* Launcher: install the game from the player's APK, settings, saves, achievements, updates, play.
 *
 * An SDL3 window; everything is drawn by hand into a 32-bit buffer (dark theme, a banner made from the
 * game's own title screen once it's installed, a sidebar of pages) and shown through an SDL texture.
 * The same code runs on every system; text comes from text.c, files and processes from os.c.
 *
 * Folder layout next to the executable:
 *   game/        installed game (bean-dreams.apk, libKumoGame.so, the compiled game library, install.json,
 *                save/, save-backups/, achievements.txt, levels.tsv, icon.png, cache/)
 *   screenshots/ screenshots taken in the game
 *   sdk/         runtime import library + header for compiling the game
 *   toolchain/   bundled compiler (Windows)          (or env BDR_TOOLCHAIN)
 *   python/      bundled embeddable Python (Windows) (or env BDR_PYTHON)
 *   translator/  recomp + tools scripts               (or env BDR_TRANSLATOR = repository root)
 *   bdr_settings.ini
 */
#include "rt.h"
#include "os.h"
#include "version.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>

/* user events (SDL_EVENT_USER + n) from worker threads */
enum { EV_PROGRESS, EV_INSTALL_DONE, EV_TITLE_DONE, EV_CHECK_DONE, EV_UPDATE_PROGRESS, EV_UPDATE_DONE, EV_FILE_CHOSEN };
static Uint32 ev_base;

static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *tex;
static float K = 1.0f;          /* pixels per layout unit */
static float density = 1.0f;    /* pixels per window coordinate (mouse events) */
static int running, need_redraw;
static SDL_AtomicInt installing;
static char last_error[512];
static int play_requested;

static void post(int code, int a, void *p) {
    SDL_Event e;
    SDL_zero(e);
    e.type = ev_base + (Uint32)code;
    e.user.code = a;
    e.user.data1 = p;
    SDL_PushEvent(&e);
}

static void redraw(void) { need_redraw = 1; }

/* ------------------------------------------------------------ install state */

static char *game_path(char *out, const char *name) { return os_join(out, OS_PATH, os_game_dir(), name, NULL); }

int rt_game_installed(void) {
    char p[OS_PATH], d[OS_PATH];
    game_path(p, "install.json");
#if defined(_WIN32)
    game_path(d, "bdr_game.dll");
#elif defined(__APPLE__)
    game_path(d, "bdr_game.dylib");
#else
    game_path(d, "bdr_game.so");
#endif
    return os_exists(p) && os_exists(d);
}

int rt_game_needs_rebuild(void) {
    char p[OS_PATH];
    char *buf = os_read_file(game_path(p, "install.json"), NULL);
    if (!buf) return 0;
    const char *v = strstr(buf, "\"translator_version\"");
    int ver = v ? atoi(strchr(v, ':') + 1) : 0;
    free(buf);
    return ver != BDR_TRANSLATOR_VERSION;
}

/* ------------------------------------------------------------ tools, child processes */

/* a bundled tool next to the exe, or the environment variable's folder + suffix, or `fallback` */
static void tool_path(char *out, const char *bundled_rel, const char *env, const char *env_suffix, const char *fallback) {
    os_join(out, OS_PATH, os_exe_dir(), bundled_rel, NULL);
    if (os_exists(out)) return;
    const char *e = SDL_getenv(env);
    if (e) { snprintf(out, OS_PATH, "%s%s", e, env_suffix); return; }
    snprintf(out, OS_PATH, "%s", fallback);
}

typedef struct { FILE *log; int cli; } ScriptCtx;

static void script_line(void *ctx, const char *line) {
    ScriptCtx *c = ctx;
    if (c->log) { fprintf(c->log, "%s\n", line); fflush(c->log); }
    if (!strncmp(line, "@@error ", 8)) snprintf(last_error, sizeof last_error, "%s", line + 8);
    else if (!strncmp(line, "@@ ", 3)) {
        char *msg = NULL;
        int pct = (int)strtol(line + 3, &msg, 10);
        msg = msg && *msg ? msg + 1 : "";
        if (c->cli) { printf("%3d%% %s\n", pct, msg); fflush(stdout); }
        else post(EV_PROGRESS, pct, SDL_strdup(msg));
    }
}

/* Run a translator script with Python; progress lines "@@ <pct> <msg>" are forwarded.
 * Returns the exit code; on failure last_error holds the reason. */
static int run_script(const char *script, const char *const *args, const char *log_name, int cli) {
    char python[OS_PATH], path[OS_PATH], rel[OS_PATH], suffix[OS_PATH], logpath[OS_PATH];
#ifdef _WIN32
    tool_path(python, "python" OS_SEP "python.exe", "BDR_PYTHON", "", "python");
#else
    tool_path(python, "python" OS_SEP "bin" OS_SEP "python3", "BDR_PYTHON", "", "python3");
#endif
    os_join(rel, sizeof rel, "translator", "tools", script, NULL);
    snprintf(suffix, sizeof suffix, OS_SEP "tools" OS_SEP "%s", script);
    tool_path(path, rel, "BDR_TRANSLATOR", suffix, rel);
    os_mkdir(os_game_dir());
    const char *argv[32];
    int n = 0;
    argv[n++] = python; argv[n++] = "-I"; argv[n++] = "-B"; argv[n++] = "-u"; argv[n++] = path;   /* -B: no .pyc inside the app */
    for (int i = 0; args[i] && n < 31; i++) argv[n++] = args[i];
    argv[n] = NULL;
    ScriptCtx c = {os_fopen(game_path(logpath, log_name), "w"), cli};
    if (c.log) { for (int i = 0; i < n; i++) fprintf(c.log, "%s%s", i ? " " : "", argv[i]); fprintf(c.log, "\n"); }
    last_error[0] = 0;
    int code = os_run(argv, os_exe_dir(), script_line, &c, NULL);
#ifdef _WIN32
    if (code < 0) snprintf(last_error, sizeof last_error, "Could not start %s.", python);
#elif defined(__APPLE__)
    if (code < 0)
        snprintf(last_error, sizeof last_error, "Python 3 was not found. Install Apple's Command Line Tools (run "
                                                "xcode-select --install in Terminal), then try again.");
#else
    if (code < 0)
        snprintf(last_error, sizeof last_error, "Python 3 was not found. Install python3 and clang with your package "
                                                "manager (for example: sudo apt install python3 clang).");
#endif
    else if (code && !last_error[0]) snprintf(last_error, sizeof last_error, "The script stopped with an error (see game" OS_SEP "%s).", log_name);
    if (c.log) fclose(c.log);
    return code ? (code < 0 ? 1 : code) : 0;
}

static int install(const char *apk, int cli) {
    char toolchain[OS_PATH], sdk[OS_PATH];
    tool_path(toolchain, "toolchain", "BDR_TOOLCHAIN", "", "");
    os_join(sdk, sizeof sdk, os_exe_dir(), "sdk", NULL);
    const char *args[] = {apk, "--game", os_game_dir(), "--toolchain", toolchain, "--sdk", sdk, NULL};
    return run_script("install_game.py", args, "install.log", cli);
}

static int SDLCALL install_thread(void *param) {
    int code = install(param, 0);
    SDL_free(param);
    post(EV_INSTALL_DONE, code, NULL);
    return 0;
}

/* --install APK: run the same installer as the launcher button, without a window (for testing). */
int rt_install_cli(const char *apk) {
    int code = install(apk, 1);
    if (code) printf("install failed: %s\n", last_error);
    return code;
}

/* ------------------------------------------------------------ title art (runs the game hidden) */

static SDL_AtomicInt grabbing;
static volatile long grab_cancel;

static void title_art_path(char *out) { os_join(out, OS_PATH, os_game_dir(), "cache", "launcher_title.png", NULL); }

static int SDLCALL grab_thread(void *unused) {
    const char *argv[] = {os_exe_path(), "--grab-title", NULL};
    int code = 1;
    for (int attempt = 0; attempt < 2 && !grab_cancel; attempt++) {   /* a new save first plays the intro: retry once */
        code = os_run(argv, os_exe_dir(), NULL, NULL, &grab_cancel);
        if (code != 3) break;
    }
    SDL_SetAtomicInt(&grabbing, 0);
    post(EV_TITLE_DONE, code, NULL);
    return 0;
}

static void start_title_grab(void) {
    if (!rt_game_installed() || rt_game_needs_rebuild() || !SDL_CompareAndSwapAtomicInt(&grabbing, 0, 1)) return;
    grab_cancel = 0;
    SDL_DetachThread(SDL_CreateThread(grab_thread, "title-art", NULL));
}

static void stop_title_grab(void) { grab_cancel = 1; }

/* ------------------------------------------------------------ drawing: back buffer + primitives */

typedef uint32_t Color;   /* 0xRRGGBB */
enum {
    C_BG = 0x1C1C21, C_SIDE = 0x151519, C_PANEL = 0x26262D, C_PANEL_HI = 0x303038, C_BORDER = 0x3A3A44,
    C_TEXT = 0xEDEDF0, C_DIM = 0xA2A2AC, C_FAINT = 0x70707A,
    C_ACCENT = 0x5BBF3A, C_ACCENT_HI = 0x6FD24C, C_ACCENT_LO = 0x3F8F27,
    C_OK = 0x1E5A31, C_OK_EDGE = 0x2F8A4C, C_OK_DOT = 0x7BE08F,
    C_WARN = 0x5A461A, C_WARN_EDGE = 0x9A7A2A, C_WARN_DOT = 0xF2C14E,
    C_ERR = 0x5A1F24, C_ERR_EDGE = 0x9A3A42, C_ERR_DOT = 0xFF7A7A,
};

static uint32_t *bb;     /* 0x00RRGGBB per pixel */
static int bb_w, bb_h;
static RtFont *f_body, *f_small, *f_nav, *f_head, *f_card, *f_play, *f_btn, *f_big, *f_key;

static int S_(float v) { return (int)lroundf(v * K); }

static void bb_resize(int w, int h) {
    if (w == bb_w && h == bb_h && bb) return;
    free(bb);
    bb = calloc((size_t)w * h, 4);
    bb_w = w;
    bb_h = h;
    if (tex) SDL_DestroyTexture(tex);
    tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
}

static inline void px_blend(uint32_t *d, Color c, float a) {
    if (a <= 0) return;
    if (a >= 1) { *d = c; return; }
    uint32_t o = *d;
    int or_ = (int)((o >> 16) & 255), og = (int)((o >> 8) & 255), ob = (int)(o & 255);
    int cr = (int)((c >> 16) & 255), cg = (int)((c >> 8) & 255), cb = (int)(c & 255);
    int r = (int)(or_ + (cr - or_) * a + 0.5f), g = (int)(og + (cg - og) * a + 0.5f), b = (int)(ob + (cb - ob) * a + 0.5f);
    *d = (uint32_t)(r << 16 | g << 8 | b);
}

/* Filled rounded rectangle (pixels), anti-aliased corners, with opacity. */
static void rrect(int x, int y, int w, int h, float r, Color c, float alpha) {
    if (r * 2 > w) r = w / 2.0f;
    if (r * 2 > h) r = h / 2.0f;
    for (int yy = y < 0 ? 0 : y; yy < y + h && yy < bb_h; yy++) {
        float cy = yy + 0.5f;
        for (int xx = x < 0 ? 0 : x; xx < x + w && xx < bb_w; xx++) {
            float cx = xx + 0.5f, cov = 1;
            float dx = cx < x + r ? x + r - cx : cx > x + w - r ? cx - (x + w - r) : 0;
            float dy = cy < y + r ? y + r - cy : cy > y + h - r ? cy - (y + h - r) : 0;
            if (dx > 0 && dy > 0) {
                float d = sqrtf(dx * dx + dy * dy) - r;
                cov = 0.5f - d;
                if (cov > 1) cov = 1;
            }
            px_blend(&bb[yy * bb_w + xx], c, cov * alpha);
        }
    }
}

static void fill(int x, int y, int w, int h, Color c) { rrect(x, y, w, h, 0, c, 1); }

/* Card: border colour, then the fill inset by one pixel. */
static void card(int x, int y, int w, int h, float r, Color fillc, Color edge) {
    rrect(x, y, w, h, r, edge, 1);
    int b = S_(1) < 1 ? 1 : S_(1);
    rrect(x + b, y + b, w - 2 * b, h - 2 * b, r - b, fillc, 1);
}

static void circle(int cx, int cy, float r, Color c) { rrect((int)(cx - r), (int)(cy - r), (int)(2 * r), (int)(2 * r), r, c, 1); }

/* Straight-alpha BGRA image at (x, y), clipped. */
static void blit(const RtImage32 *img, int x, int y, float alpha) {
    for (int j = 0; j < img->h; j++) {
        int yy = y + j;
        if (yy < 0 || yy >= bb_h) continue;
        const uint8_t *s = img->px + (size_t)j * img->w * 4;
        for (int i = 0; i < img->w; i++) {
            int xx = x + i;
            if (xx < 0 || xx >= bb_w) continue;
            const uint8_t *p = s + i * 4;
            px_blend(&bb[yy * bb_w + xx], (Color)(p[2] << 16 | p[1] << 8 | p[0]), p[3] / 255.0f * alpha);
        }
    }
}

/* ------------------------------------------------------------ text layout */

enum { DT_LEFT = 0, DT_CENTER = 1, DT_RIGHT = 2, DT_VCENTER = 4, DT_SINGLELINE = 8, DT_WORDBREAK = 16,
       DT_END_ELLIPSIS = 32, DT_PATH_ELLIPSIS = 64 };
#define ELLIPSIS "\xe2\x80\xa6"

static int text_width(const char *s, RtFont *f) { return (int)ceilf(rt_font_text_width(f, s, -1)); }

/* Fit s into w pixels: keep the start (END) or both ends (PATH), with "…" in between. */
static void ellipsize(const char *s, RtFont *f, int w, int path, char *out, size_t cap) {
    if (rt_font_text_width(f, s, -1) <= w) { snprintf(out, cap, "%s", s); return; }
    float ew = rt_font_text_width(f, ELLIPSIS, -1);
    size_t n = strlen(s);
    if (!path) {
        size_t keep = n;
        while (keep > 0 && rt_font_text_width(f, s, (int)keep) + ew > w) {
            do keep--; while (keep > 0 && ((unsigned char)s[keep] & 0xC0) == 0x80);
        }
        snprintf(out, cap, "%.*s" ELLIPSIS, (int)keep, s);
        return;
    }
    size_t head = n / 2, tail = n / 2;   /* bytes kept at the start and the end */
    while (head + tail > 0 && rt_font_text_width(f, s, (int)head) + rt_font_text_width(f, s + n - tail, -1) + ew > w) {
        if (head >= tail && head) do head--; while (head > 0 && ((unsigned char)s[head] & 0xC0) == 0x80);
        else if (tail) do tail--; while (tail > 0 && ((unsigned char)s[n - tail] & 0xC0) == 0x80);
    }
    snprintf(out, cap, "%.*s" ELLIPSIS "%s", (int)head, s, s + n - tail);
}

static void draw_line(const char *s, int len, RtFont *f, Color c, int x, int y, int w, int h, int flags, int baseline) {
    float tw = rt_font_text_width(f, s, len);
    float tx = flags & DT_CENTER ? x + (w - tw) / 2 : flags & DT_RIGHT ? x + w - tw : x;
    rt_font_draw(f, s, len, bb, bb_w, bb_h, tx, (float)baseline, c, 1, x, y, x + w, y + h);
}

/* Word-wrapped lines of s within w: calls fn for each (start, length). Returns the line count. */
static int wrap(const char *s, RtFont *f, int w, void (*fn)(void *, const char *, int, int), void *ctx) {
    int lines = 0;
    while (*s) {
        const char *best = NULL, *p = s;
        while (*p && *p != '\n') {
            const char *q = p;
            while (*q == ' ') q++;
            const char *e = q;
            while (*e && *e != ' ' && *e != '\n') e++;
            if (rt_font_text_width(f, s, (int)(e - s)) > w && best) break;
            best = e;
            p = e;
        }
        if (!best) best = p;
        if (fn) fn(ctx, s, (int)(best - s), lines);
        lines++;
        s = best;
        while (*s == ' ') s++;
        if (*s == '\n') s++;
    }
    return lines;
}

typedef struct { RtFont *f; Color c; int x, y, w, h, flags, lh; } WrapDraw;

static void wrap_draw(void *ctx, const char *s, int len, int line) {
    WrapDraw *d = ctx;
    int top = d->y + line * d->lh;
    draw_line(s, len, d->f, d->c, d->x, d->y, d->w, d->h, d->flags, top + (int)lroundf(rt_font_ascent(d->f)));
}

static void text(const char *s, RtFont *f, Color c, int x, int y, int w, int h, int flags) {
    int lh = (int)ceilf(rt_font_line_height(f));
    if (flags & DT_WORDBREAK) {
        WrapDraw d = {f, c, x, y, w, h, flags, lh};
        wrap(s, f, w, wrap_draw, &d);
        return;
    }
    char buf[1024];
    if (flags & (DT_END_ELLIPSIS | DT_PATH_ELLIPSIS)) { ellipsize(s, f, w, (flags & DT_PATH_ELLIPSIS) != 0, buf, sizeof buf); s = buf; }
    int top = flags & DT_VCENTER ? y + (h - lh) / 2 : y;
    draw_line(s, -1, f, c, x, y, w, h, flags, top + (int)lroundf(rt_font_ascent(f)));
}

static int text_height(const char *s, RtFont *f, int w) {
    return wrap(s, f, w, NULL, NULL) * (int)ceilf(rt_font_line_height(f));
}

static void make_fonts(void) {
    f_body = rt_font_get(RT_FONT_REGULAR, 15 * K);
    f_small = rt_font_get(RT_FONT_REGULAR, 13 * K);
    f_nav = rt_font_get(RT_FONT_SEMIBOLD, 16 * K);
    f_head = rt_font_get(RT_FONT_SEMIBOLD, 22 * K);
    f_card = rt_font_get(RT_FONT_SEMIBOLD, 16 * K);
    f_play = rt_font_get(RT_FONT_BOLD, 30 * K);
    f_btn = rt_font_get(RT_FONT_SEMIBOLD, 14 * K);
    f_big = rt_font_get(RT_FONT_BOLD, 40 * K);
    f_key = rt_font_get(RT_FONT_SEMIBOLD, 13 * K);
}

/* ------------------------------------------------------------ hit testing */

enum {
    H_NONE, H_NAV, H_PLAY = 20, H_SAVE, H_QUIT, H_INSTALL, H_SHORTCUT, H_EDIT,
    H_DROP = 40, H_TOGGLE = 80, H_SLIDER = 120, H_CELL = 140, H_DEFAULTS = 200, H_LIST = 210,
    H_RESTORE = 300, H_BACKUP, H_FOLDER, H_OPEN_GAME, H_OPEN_SHOTS, H_OPEN_ICONS, H_OPEN_LOG, H_OPEN_LICENSES, H_RETITLE, H_UPDATE, H_CHECK_UPDATE,
    H_DROP_ITEM = 400, H_DROP_BACKDROP = 499,
};
typedef struct { int x0, y0, x1, y1, id; } Hit;
static Hit hits[200];
static int n_hits, hover, pressed;

static void hit(int x, int y, int w, int h, int id) {
    if (n_hits < (int)(sizeof hits / sizeof *hits)) hits[n_hits++] = (Hit){x, y, x + w, y + h, id};
}

static int hit_at(int x, int y) {
    for (int i = n_hits - 1; i >= 0; i--)
        if (x >= hits[i].x0 && x < hits[i].x1 && y >= hits[i].y0 && y < hits[i].y1) return hits[i].id;
    return H_NONE;
}

static Hit hit_rect(int id) {
    for (int i = 0; i < n_hits; i++) if (hits[i].id == id) return hits[i];
    return (Hit){0};
}

/* ------------------------------------------------------------ dialogs */

static int ask(const char *title, const char *msg, int cancel) {   /* 1 yes, 0 no, -1 cancel */
    SDL_MessageBoxButtonData b[3] = {
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Yes"},
        {cancel ? 0 : SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "No"},
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, -1, "Cancel"},
    };
    SDL_MessageBoxData d = {SDL_MESSAGEBOX_INFORMATION, win, title, msg, cancel ? 3 : 2, b, NULL};
    int r = 0;
    if (!SDL_ShowMessageBox(&d, &r)) return 0;
    return r;
}

static void inform(const char *title, const char *msg, int error) {
    SDL_ShowSimpleMessageBox(error ? SDL_MESSAGEBOX_ERROR : SDL_MESSAGEBOX_INFORMATION, title, msg, win);
}

/* ------------------------------------------------------------ state */

enum { P_PLAY, P_DISPLAY, P_GRAPHICS, P_GAMEPLAY, P_CONTROLS, P_SAVES, P_ACHIEVEMENTS, P_ABOUT, P_COUNT };
static const char *PAGE_NAMES[P_COUNT] = {"Play", "Display", "Graphics", "Gameplay", "Controls", "Saves",
                                          "Achievements", "About"};
static int page;
static RtSettings opt, opt_saved;
static int install_pct;
static char install_msg[512];
static RtImage32 *title_src, *banner;
static int banner_w, banner_h;
static int capturing = -1, capture_col;   /* controls: action row and column (0 key, 1 key 2, 2 pad) */
static int slider_drag;
static int saves_sel = -1, saves_scroll, ach_scroll;
static char saves_names[64][64];
static int saves_count;
static char flash[128];
static Uint64 flash_until;
static int edit_focus;                    /* the Discord ID field has the keyboard */
static int drop_open = -1;                /* an open dropdown list */
static int drop_x, drop_y, drop_w;

static int dirty(void) { return memcmp(&opt, &opt_saved, sizeof opt) != 0; }
static void save_settings(void) { rt_settings_save(&opt); opt_saved = opt; }
static void say(const char *msg) { snprintf(flash, sizeof flash, "%s", msg); flash_until = SDL_GetTicks() + 3500; redraw(); }

static const struct { int w, h; const char *label; } SIZES[] = {
    {1280, 720, "1280 × 720"}, {1600, 900, "1600 × 900"}, {1920, 1080, "1920 × 1080"},
    {2560, 1080, "2560 × 1080 (21:9)"}, {2560, 1440, "2560 × 1440"}, {3440, 1440, "3440 × 1440 (21:9)"},
    {3840, 1080, "3840 × 1080 (32:9)"}, {3840, 2160, "3840 × 2160"},
};
#define N_SIZES ((int)(sizeof SIZES / sizeof *SIZES))
static const int MSAA[] = {0, 2, 4, 8};
static const int SCALES[] = {50, 75, 100, 125, 150, 200};
static const int BACKUPS[] = {0, 5, 10, 20};
static int index_of(const int *arr, int n, int v, int def) { for (int i = 0; i < n; i++) if (arr[i] == v) return i; return def; }

/* dropdowns: id -> options */
enum { D_SIZE, D_RENDERER, D_MSAA, D_SCALE, D_FILTER, D_BACKUPS, D_COUNT };
static int drop_count(int d) {
    switch (d) {
    case D_SIZE: return N_SIZES;
    case D_RENDERER: return 3;
    case D_MSAA: return 4;
    case D_SCALE: return 6;
    case D_FILTER: return 2;
    case D_BACKUPS: return 4;
    }
    return 0;
}
static void drop_label(int d, int i, char *out) {
#ifdef _WIN32
    static const char *R[] = {"Automatic", "Driver OpenGL ES", "ANGLE (Direct3D 11)"};
#elif defined(__APPLE__)
    static const char *R[] = {"Automatic", "Driver OpenGL ES", "ANGLE (Metal)"};
#else
    static const char *R[] = {"Automatic", "Driver OpenGL ES", "ANGLE (Vulkan)"};
#endif
    static const char *M[] = {"Off", "2× MSAA", "4× MSAA", "8× MSAA"};
    static const char *F[] = {"Smooth", "Crisp pixels"};
    static const char *B[] = {"Off", "Keep 5", "Keep 10", "Keep 20"};
    switch (d) {
    case D_SIZE: strcpy(out, SIZES[i].label); break;
    case D_RENDERER: strcpy(out, R[i]); break;
    case D_MSAA: strcpy(out, M[i]); break;
    case D_SCALE: snprintf(out, 32, "%d%%", SCALES[i]); break;
    case D_FILTER: strcpy(out, F[i]); break;
    case D_BACKUPS: strcpy(out, B[i]); break;
    }
}
static int drop_get(int d) {
    switch (d) {
    case D_SIZE: for (int i = 0; i < N_SIZES; i++) if (SIZES[i].w == opt.width && SIZES[i].h == opt.height) return i; return 0;
    case D_RENDERER: return !strcmp(opt.renderer, "native") ? 1 : !strcmp(opt.renderer, "angle") ? 2 : 0;
    case D_MSAA: return index_of(MSAA, 4, opt.msaa, 0);
    case D_SCALE: return index_of(SCALES, 6, opt.render_scale, 2);
    case D_FILTER: return opt.pixel_filter ? 1 : 0;
    case D_BACKUPS: return index_of(BACKUPS, 4, opt.backups, 2);
    }
    return 0;
}
static void drop_set(int d, int i) {
    switch (d) {
    case D_SIZE: opt.width = SIZES[i].w; opt.height = SIZES[i].h; break;
    case D_RENDERER: strcpy(opt.renderer, (const char *[]){"auto", "native", "angle"}[i]); break;
    case D_MSAA: opt.msaa = MSAA[i]; break;
    case D_SCALE: opt.render_scale = SCALES[i]; break;
    case D_FILTER: opt.pixel_filter = i; break;
    case D_BACKUPS: opt.backups = BACKUPS[i]; break;
    }
}

/* toggles */
enum { T_FULL, T_EXCL, T_VSYNC, T_TIMER, T_TOASTS, T_CURSOR, T_RUMBLE, T_COUNT };
static int *toggle_ptr(int t) {
    switch (t) {
    case T_FULL: return &opt.fullscreen;
    case T_EXCL: return &opt.fullscreen_exclusive;
    case T_VSYNC: return &opt.vsync;
    case T_TIMER: return &opt.timer;
    case T_TOASTS: return &opt.toasts;
    case T_CURSOR: return &opt.hide_cursor;
    case T_RUMBLE: return &opt.rumble;
    }
    return NULL;
}

/* ------------------------------------------------------------ widgets */

#define WIN_W 980
#define WIN_H 770
#define BANNER_H 280
#define SIDE_W 196

static int content_x(void) { return S_(SIDE_W + 24); }
static int content_w(void) { return bb_w - content_x() - S_(24); }

static void button(int id, const char *label, int x, int y, int w, int h, int enabled, int accent) {
    Color fillc = accent ? (hover == id ? C_ACCENT_HI : C_ACCENT) : (hover == id && enabled ? C_PANEL_HI : C_PANEL);
    if (!enabled) fillc = accent ? 0x34343C : 0x232329;
    if (pressed == id && enabled) fillc = accent ? C_ACCENT_LO : C_BORDER;
    card(x, y, w, h, S_(5), fillc, accent ? fillc : C_BORDER);
    text(label, f_btn, enabled ? (accent ? 0xFFFFFF : C_TEXT) : C_FAINT, x, y, w, h, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (enabled) hit(x, y, w, h, id);
}

static void label_row(const char *label, const char *help, int y) {
    int x = content_x();
    text(label, f_body, C_TEXT, x, y, S_(250), S_(22), DT_SINGLELINE | DT_VCENTER);
    if (help) text(help, f_small, C_DIM, x, y + S_(22), S_(290), S_(18), DT_SINGLELINE | DT_END_ELLIPSIS);
}

static void chevron(int cx, int cy, Color c) {
    for (int i = 0; i < S_(5); i++) {
        fill(cx - S_(5) + i, cy - S_(2) + i, 1 + S_(1), 1 + S_(1), c);
        fill(cx + S_(4) - i, cy - S_(2) + i, 1 + S_(1), 1 + S_(1), c);
    }
}

static void dropdown(int d, int x, int y, int w, int enabled) {
    int id = H_DROP + d, h = S_(32);
    card(x, y, w, h, S_(5), enabled && (hover == id || drop_open == d) ? C_PANEL_HI : C_PANEL, drop_open == d ? C_ACCENT : C_BORDER);
    char s[64];
    drop_label(d, drop_get(d), s);
    text(s, f_body, enabled ? C_TEXT : C_FAINT, x + S_(12), y, w - S_(40), h, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    chevron(x + w - S_(18), y + h / 2, enabled ? C_DIM : C_FAINT);
    if (enabled) hit(x, y, w, h, id);
}

/* the open dropdown's list, drawn last so it covers the page */
static void draw_drop_list(void) {
    if (drop_open < 0) return;
    hit(0, 0, bb_w, bb_h, H_DROP_BACKDROP);   /* a click anywhere else closes it */
    int n = drop_count(drop_open), rh = S_(30), lh = n * rh + S_(8);
    int y = drop_y + S_(36);
    if (y + lh > bb_h - S_(8)) y = drop_y - S_(4) - lh;   /* no room below: open upwards */
    rrect(drop_x + S_(2), y + S_(4), drop_w, lh, S_(6), 0x000000, 0.35f);
    card(drop_x, y, drop_w, lh, S_(6), 0x2A2A32, C_BORDER);
    int cur = drop_get(drop_open);
    for (int i = 0; i < n; i++) {
        int ry = y + S_(4) + i * rh, id = H_DROP_ITEM + i;
        if (hover == id) rrect(drop_x + S_(4), ry, drop_w - S_(8), rh, S_(4), C_PANEL_HI, 1);
        if (i == cur) rrect(drop_x + S_(10), ry + rh / 2 - S_(3), S_(6), S_(6), S_(3), C_ACCENT, 1);
        char s[64];
        drop_label(drop_open, i, s);
        text(s, f_body, i == cur ? 0xFFFFFF : C_TEXT, drop_x + S_(24), ry, drop_w - S_(32), rh, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        hit(drop_x + S_(4), ry, drop_w - S_(8), rh, id);
    }
}

static void toggle(int t, int x, int y) {
    int id = H_TOGGLE + t, on = *toggle_ptr(t), w = S_(44), h = S_(24);
    rrect(x, y, w, h, h / 2.0f, on ? (hover == id ? C_ACCENT_HI : C_ACCENT) : (hover == id ? 0x4A4A54 : 0x3E3E48), 1);
    circle(on ? x + w - h / 2 : x + h / 2, y + h / 2, h / 2.0f - S_(3), 0xFFFFFF);
    hit(x, y, w, h, id);
}

static void setting_toggle(int t, const char *label, const char *help, int y) {
    label_row(label, help, y);
    toggle(t, content_x() + S_(300), y + S_(4));
}

static void setting_drop(int d, const char *label, const char *help, int y, int enabled) {
    label_row(label, help, y);
    dropdown(d, content_x() + S_(300), y, S_(300), enabled);
}

static void note(const char *s, int y) {
    text(s, f_small, C_DIM, content_x(), y, content_w(), S_(60), DT_WORDBREAK);
}

static void heading(const char *s) {
    text(s, f_head, C_TEXT, content_x(), S_(BANNER_H + 14), content_w(), S_(32), DT_SINGLELINE | DT_VCENTER);
}

/* ------------------------------------------------------------ banner and icon */

static void load_title_art(void) {
    if (title_src) { rt_image_free(title_src); title_src = NULL; }
    if (banner) { rt_image_free(banner); banner = NULL; }
    char p[OS_PATH];
    title_art_path(p);
    if (os_exists(p)) title_src = rt_image_load(p);
}

static void load_icon(void) {
    if (!rt_game_installed()) return;
    RtImage32 *icon = rt_game_icon();
    if (!icon) return;
    SDL_Surface *s = rt_image_surface(icon);
    if (s) { SDL_SetWindowIcon(win, s); SDL_DestroySurface(s); }
    rt_image_free(icon);
}

static void draw_banner(void) {
    int w = bb_w, h = S_(BANNER_H);
    if (title_src) {
        if (!banner || banner_w != w || banner_h != h) {
            if (banner) rt_image_free(banner);
            /* cover the banner, centred a little below the middle of the frame where the logo sits */
            float sc = (float)w / title_src->w, vis = h / sc;
            if (vis > title_src->h) { sc = (float)h / title_src->h; vis = (float)title_src->h; }
            float sw = w / sc, sx = (title_src->w - sw) / 2, sy = title_src->h * 0.55f - vis / 2;
            if (sy < 0) sy = 0;
            if (sy + vis > title_src->h) sy = title_src->h - vis;
            banner = rt_image_resample(title_src, sx, sy, sw, vis, w, h);
            banner_w = w;
            banner_h = h;
        }
        blit(banner, 0, 0, 1);
    } else {
        /* no artwork until the game is installed and has shown its title screen: a plain header */
        for (int y = 0; y < h; y++) {
            float t = (float)y / h;
            int r = (int)(0x26 + (0x1C - 0x26) * t), g = (int)(0x26 + (0x1C - 0x26) * t), b = (int)(0x2E + (0x21 - 0x2E) * t);
            for (int x = 0; x < w; x++) bb[y * bb_w + x] = (uint32_t)(r << 16 | g << 8 | b);
        }
        text("Bean Dreams", f_big, 0xFFFFFF, 0, h / 2 - S_(46), w, S_(60), DT_CENTER | DT_SINGLELINE);
        const char *sub = !rt_game_installed() ? "Recompiled   ·   install the game to begin"
                          : SDL_GetAtomicInt(&grabbing) ? "Recompiled   ·   preparing title art…"
                          : "Recompiled";
        text(sub, f_card, C_DIM, 0, h / 2 + S_(14), w, S_(30), DT_CENTER | DT_SINGLELINE);
    }
    /* fade into the window background */
    int fade = S_(56);
    for (int y = h - fade; y < h; y++) {
        float a = (float)(y - (h - fade)) / fade;
        for (int x = 0; x < w; x++) px_blend(&bb[y * bb_w + x], C_BG, a * a);
    }
}

/* ------------------------------------------------------------ pages */

static void read_install_info(char *game, size_t cap) {
    game[0] = 0;
    char p[OS_PATH];
    char *buf = os_read_file(game_path(p, "install.json"), NULL);
    if (!buf) return;
    const char *g = strstr(buf, "\"game\"");
    if (g && (g = strchr(g + 6, '"'))) {
        const char *e = strchr(g + 1, '"');
        if (e && (size_t)(e - g - 1) < cap) { memcpy(game, g + 1, (size_t)(e - g - 1)); game[e - g - 1] = 0; }
    }
    free(buf);
}

/* ------------------------------------------------------------ updates */

static RtUpdate upd;                     /* the last check's result */
static SDL_AtomicInt checking, updating;
static int update_pct;
static char update_err[256];

static int SDLCALL check_thread(void *unused) {
    RtUpdate *u = SDL_malloc(sizeof *u);
    rt_update_check(u);
    post(EV_CHECK_DONE, 0, u);
    return 0;
}

static void start_update_check(void) {
    if (SDL_GetAtomicInt(&updating) || !SDL_CompareAndSwapAtomicInt(&checking, 0, 1)) return;
    SDL_DetachThread(SDL_CreateThread(check_thread, "update-check", NULL));
}

static void update_progress(int pct, void *ctx) { post(EV_UPDATE_PROGRESS, pct, NULL); }

static int SDLCALL update_thread(void *unused) {
    update_err[0] = 0;
    int ok = rt_update_download_and_apply(&upd, update_progress, NULL, update_err, sizeof update_err);
    post(EV_UPDATE_DONE, ok, NULL);
    return 0;
}

static void start_update(void) {
    if (upd.state != RT_UPDATE_AVAILABLE || SDL_GetAtomicInt(&updating) || SDL_GetAtomicInt(&installing)) return;
    char q[300];
    snprintf(q, sizeof q, "Download and install Bean Dreams Recomp %s?\n\nYour installed game, saves and settings are kept. "
                          "The launcher restarts when it's done.", upd.latest);
    if (ask("Update", q, 0) != 1) return;
    stop_title_grab();
    SDL_SetAtomicInt(&updating, 1);
    update_pct = 0;
    SDL_DetachThread(SDL_CreateThread(update_thread, "update", NULL));
}

static void update_status(char *out, int cap) {
    if (SDL_GetAtomicInt(&updating)) snprintf(out, (size_t)cap, "Downloading %s… %d%%", upd.latest, update_pct);
    else if (SDL_GetAtomicInt(&checking)) snprintf(out, (size_t)cap, "Checking for updates…");
    else switch (upd.state) {
    case RT_UPDATE_AVAILABLE: snprintf(out, (size_t)cap, "Version %s is available (you have %s).", upd.latest, upd.current); break;
    case RT_UPDATE_CURRENT: snprintf(out, (size_t)cap, "You have the latest version (%s).", upd.current); break;
    case RT_UPDATE_NO_RELEASES: snprintf(out, (size_t)cap, "No releases have been published yet."); break;
    case RT_UPDATE_ERROR: snprintf(out, (size_t)cap, "Couldn't reach GitHub to check for updates."); break;
    default: snprintf(out, (size_t)cap, "Updates come from the project's GitHub releases."); break;
    }
}

static void page_play(void) {
    int x = content_x(), w = content_w(), y = S_(BANNER_H + 18);
    int inst = rt_game_installed(), rebuild = inst && rt_game_needs_rebuild(), busy = SDL_GetAtomicInt(&installing);
    Color bg = C_PANEL, edge = C_BORDER, dot = C_DIM;
    const char *title;
    char sub[700];
    if (busy) { title = "Installing…"; snprintf(sub, sizeof sub, "%s", install_msg); dot = C_ACCENT; }
    else if (last_error[0]) { bg = C_ERR; edge = C_ERR_EDGE; dot = C_ERR_DOT; title = "Installation failed"; snprintf(sub, sizeof sub, "%s", last_error); }
    else if (rebuild) { bg = C_WARN; edge = C_WARN_EDGE; dot = C_WARN_DOT; title = "Update needed";
                        snprintf(sub, sizeof sub, "This version needs to rebuild the game code from your APK (about half a minute)."); }
    else if (inst) { bg = C_OK; edge = C_OK_EDGE; dot = C_OK_DOT; title = "Ready to play"; snprintf(sub, sizeof sub, "%s", os_game_dir()); }
    else { title = "Not installed"; snprintf(sub, sizeof sub, "Choose your Bean Dreams APK. The game code is translated and compiled on this computer."); }
    int ch = S_(busy ? 82 : 62);
    card(x, y, w, ch, S_(7), bg, edge);
    circle(x + S_(24), y + S_(22), S_(5.5f), dot);
    text(title, f_card, C_TEXT, x + S_(44), y + S_(9), w - S_(60), S_(24), DT_SINGLELINE | DT_VCENTER);
    text(sub, f_small, 0xD6D6DC, x + S_(44), y + S_(32), w - S_(60), S_(20), DT_SINGLELINE | DT_PATH_ELLIPSIS);
    if (busy) {
        int bx = x + S_(44), bw = w - S_(64), by = y + S_(60);
        rrect(bx, by, bw, S_(8), S_(4), 0x3E3E48, 1);
        rrect(bx, by, bw * install_pct / 100 > S_(8) ? bw * install_pct / 100 : S_(8), S_(8), S_(4), C_ACCENT, 1);
    }
    y += ch + S_(16);

    const char *bl = rebuild ? "Rebuild" : inst ? "Reinstall from APK…" : "Choose APK…";
    button(H_INSTALL, bl, x, y, S_(230), S_(32), !busy, !inst && !busy);
    text("Your own Bean Dreams APK (version 4.8 for Android), or drop it on this window.", f_small, C_DIM,
         x + S_(246), y, w - S_(246), S_(32), DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    y += S_(44);
#if defined(_WIN32) || defined(__linux__)
#ifdef _WIN32
    button(H_SHORTCUT, "Create desktop shortcut", x, y, S_(230), S_(32), inst && !busy, 0);
#else
    button(H_SHORTCUT, "Add to applications menu", x, y, S_(230), S_(32), inst && !busy, 0);
#endif
    text("Opens this launcher, with the game's own icon.", f_small, C_DIM, x + S_(246), y, w - S_(246), S_(32),
         DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
#endif
    y += S_(56);

    if (inst) {
        char game[128], line[300];
        read_install_info(game, sizeof game);
        snprintf(line, sizeof line, "%s   ·   translated and compiled on this computer", *game ? game : "Bean Dreams");
        text(line, f_small, C_FAINT, x, y, w, S_(20), DT_SINGLELINE);
    }
    if (upd.state == RT_UPDATE_AVAILABLE || SDL_GetAtomicInt(&updating)) {   /* update card at the bottom of the page */
        int ch2 = S_(62), cy = bb_h - S_(56) - ch2;
        card(x, cy, w, ch2, S_(7), 0x22303A, 0x3C6E8F);
        circle(x + S_(24), cy + S_(22), S_(5.5f), 0x6FC3F7);
        char t[160], st[200];
        snprintf(t, sizeof t, "Update available: %s", upd.latest);
        update_status(st, sizeof st);
        text(t, f_card, C_TEXT, x + S_(44), cy + S_(9), w - S_(220), S_(24), DT_SINGLELINE | DT_VCENTER);
        text(st, f_small, 0xD6D6DC, x + S_(44), cy + S_(32), w - S_(220), S_(20), DT_SINGLELINE | DT_END_ELLIPSIS);
        if (SDL_GetAtomicInt(&updating)) {
            int bx = x + w - S_(170), bw = S_(150), by = cy + S_(27);
            rrect(bx, by, bw, S_(8), S_(4), 0x3E3E48, 1);
            rrect(bx, by, bw * update_pct / 100 > S_(8) ? bw * update_pct / 100 : S_(8), S_(8), S_(4), 0x6FC3F7, 1);
        } else {
            button(H_UPDATE, "Update now", x + w - S_(160), cy + S_(15), S_(140), S_(32), !busy, 1);
        }
    }
}

static void page_display(void) {
    heading("Display");
    int y = S_(BANNER_H + 60), step = S_(52);
    setting_drop(D_SIZE, "Window size", "Size of the game window", y, 1); y += step;
    setting_toggle(T_FULL, "Fullscreen", "F11 or Alt+Enter switches while playing", y); y += step;
    setting_toggle(T_EXCL, "Exclusive fullscreen", "Switches the display mode, not borderless", y); y += step;
    setting_toggle(T_VSYNC, "Vertical sync", "Matches your display's refresh rate", y); y += step + S_(8);
    note("The game's logic always runs at 60 updates per second, as on the phone. Wide screens up to 21:9 show more of "
         "each level; wider ones are pillarboxed.", y);
}

static void page_graphics(void) {
    heading("Graphics");
    int y = S_(BANNER_H + 60), step = S_(52);
    setting_drop(D_RENDERER, "Renderer", "Automatic tries the driver first, then ANGLE", y, 1); y += step;
    setting_drop(D_MSAA, "Anti-aliasing", "Smooths edges (at 100% render scale)", y, opt.render_scale == 100); y += step;
    setting_drop(D_SCALE, "Render scale", "Resolution the game renders at", y, 1); y += step;
    setting_drop(D_FILTER, "Scaling filter", "Crisp pixels keeps pixel art sharp", y, opt.render_scale != 100); y += step + S_(8);
    note("Anti-aliasing applies at 100% render scale; the scaling filter applies at any other scale.", y);
}

static void page_gameplay(void) {
    heading("Gameplay");
    int x = content_x(), y = S_(BANNER_H + 60), step = S_(52);
    label_row("Volume", "Music and sound effects", y);
    int sx = x + S_(300), sw = S_(240), sy = y + S_(14);
    rrect(sx, sy - S_(2), sw, S_(6), S_(3), 0x3E3E48, 1);
    rrect(sx, sy - S_(2), sw * opt.volume / 100, S_(6), S_(3), C_ACCENT, 1);
    circle(sx + sw * opt.volume / 100, sy + S_(1), S_(9), hover == H_SLIDER || slider_drag ? 0xFFFFFF : 0xE6E6EA);
    hit(sx - S_(10), sy - S_(12), sw + S_(20), S_(26), H_SLIDER);
    char v[16];
    snprintf(v, sizeof v, "%d%%", opt.volume);
    text(v, f_body, C_TEXT, sx + sw + S_(18), y, S_(60), S_(26), DT_SINGLELINE | DT_VCENTER);
    y += step;
    setting_toggle(T_TIMER, "Speedrun timer", "Level times in game time; F3 while playing", y); y += step;
    setting_toggle(T_TOASTS, "Achievement pop-ups", "Shown in a corner when you earn one", y); y += step;
    setting_toggle(T_CURSOR, "Hide the mouse cursor", "While playing; it comes back when moved", y); y += step;
    setting_drop(D_BACKUPS, "Save backups", "Copied each time you start the game", y, 1); y += step;
    label_row("Discord \"Now playing\"", "Your Discord application ID (optional)", y);
    /* a text field of its own: SDL text input, Backspace, Ctrl+V */
    int ex = x + S_(300), ew = S_(300), eh = S_(32);
    card(ex, y, ew, eh, S_(5), C_PANEL, edit_focus ? C_ACCENT : hover == H_EDIT ? 0x55555F : C_BORDER);
    if (opt.discord_id[0]) text(opt.discord_id, f_body, C_TEXT, ex + S_(10), y, ew - S_(20), eh, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    else if (!edit_focus) text("Not set", f_body, C_FAINT, ex + S_(10), y, ew - S_(20), eh, DT_SINGLELINE | DT_VCENTER);
    if (edit_focus) {
        int cx = ex + S_(10) + text_width(opt.discord_id, f_body) + S_(1);
        fill(cx, y + S_(8), S_(1) < 1 ? 1 : S_(1), eh - S_(16), C_TEXT);
    }
    hit(ex, y, ew, eh, H_EDIT);
}

static int pad_ps;   /* the last controller connected or pressed is a PlayStation one */

static const char *pad_display(const char *n) {
    static const struct { const char *sdl, *nice; } P[] = {
        {"a", "Cross"}, {"b", "Circle"}, {"x", "Square"}, {"y", "Triangle"}, {"back", "Share / Create"},
        {"start", "Options"}, {"guide", "PS"}, {"leftshoulder", "L1"}, {"rightshoulder", "R1"}, {"leftstick", "L3"},
        {"rightstick", "R3"}, {"misc1", "Mic"}, {"touchpad", "Touchpad"},
    };
    if (pad_ps)
        for (unsigned i = 0; i < sizeof P / sizeof *P; i++) if (!strcmp(n, P[i].sdl)) return P[i].nice;
    static const struct { const char *sdl, *nice; } M[] = {
        {"a", "A"}, {"b", "B"}, {"x", "X"}, {"y", "Y"}, {"back", "Back / View"}, {"start", "Start / Menu"},
        {"guide", "Guide"}, {"leftshoulder", "LB"}, {"rightshoulder", "RB"}, {"leftstick", "Left stick"},
        {"rightstick", "Right stick"}, {"dpup", "D-pad up"}, {"dpdown", "D-pad down"}, {"dpleft", "D-pad left"},
        {"dpright", "D-pad right"}, {"misc1", "Share"},
    };
    for (unsigned i = 0; i < sizeof M / sizeof *M; i++) if (!strcmp(n, M[i].sdl)) return M[i].nice;
    return n;
}

static void page_controls(void) {
    heading("Controls");
    int x = content_x(), w = content_w(), y = S_(BANNER_H + 56);
    int c0 = S_(250), cw = (w - c0) / 3;
    const char *cols[] = {"Key", "Key 2", "Controller"};
    text("Action", f_key, C_FAINT, x, y, c0, S_(20), DT_SINGLELINE);
    for (int c = 0; c < 3; c++) text(cols[c], f_key, C_FAINT, x + c0 + c * cw + S_(6), y, cw, S_(20), DT_SINGLELINE);
    y += S_(24);
    for (int a = 0; a < ACT_COUNT; a++) {
        int rh = S_(27);   /* 27, not 30: all the rows still fit above the note */
        if (a & 1) rrect(x - S_(8), y, w + S_(8), rh, S_(5), 0x222228, 1);
        text(rt_actions[a].label, f_body, C_TEXT, x, y, c0, rh, DT_SINGLELINE | DT_VCENTER);
        for (int c = 0; c < 3; c++) {
            const char *v = c == 0 ? opt.key1[a] : c == 1 ? opt.key2[a] : opt.pad[a];
            int id = H_CELL + a * 3 + c, cx = x + c0 + c * cw, cy = y + S_(4);
            if (c == 2 && (a <= ACT_BACK || a == ACT_RESTART)) {   /* the game's own controller layout: fixed */
                static const char *fixed[] = {"D-pad / stick ←", "D-pad / stick →", "A", "B"},
                                  *fixed_ps[] = {"D-pad / stick ←", "D-pad / stick →", "Cross", "Circle"};
                const char *f = a == ACT_RESTART ? (pad_ps ? "L1 or Square" : "LB or X") : pad_ps ? fixed_ps[a] : fixed[a];
                text(f, f_btn, C_DIM, cx, cy, cw - S_(10), rh - S_(8), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                continue;
            }
            int cap = capturing == a && capture_col == c;
            card(cx, cy, cw - S_(10), rh - S_(8), S_(5), cap ? C_ACCENT_LO : hover == id ? C_PANEL_HI : C_PANEL, cap ? C_ACCENT : C_BORDER);
            const char *s = cap ? (c == 2 ? "Press a button…" : "Press a key…")
                                : *v ? (c == 2 ? pad_display(v) : v) : "—";
            text(s, f_btn, cap ? 0xFFFFFF : *v ? C_TEXT : C_FAINT, cx, cy, cw - S_(10), rh - S_(8), DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            hit(cx, cy, cw - S_(10), rh - S_(8), id);
        }
        y += rh;
    }
    y += S_(10);
    button(H_DEFAULTS, "Reset to defaults", x, y, S_(160), S_(30), 1, 0);
    text("Controller rumble", f_body, C_TEXT, x + S_(250), y, S_(170), S_(30), DT_SINGLELINE | DT_VCENTER);
    toggle(T_RUMBLE, x + S_(410), y + S_(3));
    y += S_(40);
    note(pad_ps ? "Click a box, then press a key or button (right-click clears, Esc cancels). Controllers: d-pad or "
                  "stick to move and pick levels, Cross select, Circle back, Options pause; zoomed out, either stick "
                  "pans the map."
                : "Click a box, then press a key or button (right-click clears, Esc cancels). Controllers: d-pad or "
                  "stick to move and pick levels, A select, B back, Start pause; zoomed out, either stick pans the map.",
         y);
}

static void saves_reload(void) {
    saves_count = rt_saves_list(saves_names, 64);
    if (saves_sel >= saves_count) saves_sel = saves_count - 1;
}

static void page_saves(void) {
    heading("Saves");
    int x = content_x(), w = content_w(), y = S_(BANNER_H + 54);
    note("A backup of your save is made each time you start the game, if it changed (how many are kept is under Gameplay). "
         "Restoring one first backs up your current save.", y);
    y += S_(42);
    int rh = S_(30), rows = 7, lh = rows * rh;
    card(x, y, w, lh + S_(2), S_(6), 0x202026, C_BORDER);
    if (!saves_count) text("No backups yet.", f_body, C_FAINT, x, y, w, lh, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (saves_scroll > saves_count - rows) saves_scroll = saves_count - rows;
    if (saves_scroll < 0) saves_scroll = 0;
    for (int i = 0; i < rows && saves_scroll + i < saves_count; i++) {
        int k = saves_scroll + i, ry = y + S_(1) + i * rh, id = H_LIST + i;
        if (k == saves_sel) rrect(x + S_(4), ry + S_(2), w - S_(8), rh - S_(4), S_(4), C_ACCENT_LO, 1);
        else if (hover == id) rrect(x + S_(4), ry + S_(2), w - S_(8), rh - S_(4), S_(4), C_PANEL_HI, 1);
        text(saves_names[k], f_body, C_TEXT, x + S_(16), ry, w - S_(32), rh, DT_SINGLELINE | DT_VCENTER);
        if (k == 0) text("newest", f_small, k == saves_sel ? 0xDDEEDD : C_FAINT, x, ry, w - S_(16), rh, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
        hit(x, ry, w, rh, id);
    }
    y += lh + S_(14);
    button(H_RESTORE, "Restore", x, y, S_(130), S_(32), saves_sel >= 0, 0);
    button(H_BACKUP, "Back up now", x + S_(140), y, S_(130), S_(32), rt_game_installed(), 0);
    button(H_FOLDER, "Open folder", x + S_(280), y, S_(130), S_(32), 1, 0);
}

/* The player's own achievement icons (game/achievement-icons), scaled for the list: full colour for
 * earned ones, a dim greyscale copy for the rest. Reloaded when the size changes or on request. */
static RtImage32 *ach_icon[64][2];
static int ach_icon_px = -1;

static void ach_icons_free(void) {
    for (int k = 0; k < 64; k++)
        for (int g = 0; g < 2; g++) { if (ach_icon[k][g]) rt_image_free(ach_icon[k][g]); ach_icon[k][g] = NULL; }
    ach_icon_px = -1;
}

static void ach_icons_load(const RtAchievement *all, int total, int px) {
    if (px == ach_icon_px) return;
    ach_icons_free();
    ach_icon_px = px;
    for (int k = 0; k < total && k < 64; k++) {
        RtImage32 *src = rt_achievement_icon(all[k].id);
        if (!src) continue;
        RtImage32 *c = rt_image_resample(src, 0, 0, (float)src->w, (float)src->h, px, px);
        rt_image_free(src);
        RtImage32 *g = rt_image_new(px, px);
        for (int i = 0; i < px * px; i++) {
            const uint8_t *s = c->px + i * 4;
            uint8_t l = (uint8_t)((s[0] * 29 + s[1] * 150 + s[2] * 77) >> 8);
            uint8_t *d = g->px + i * 4;
            d[0] = d[1] = d[2] = l;
            d[3] = s[3];
        }
        ach_icon[k][0] = c;
        ach_icon[k][1] = g;
    }
}

/* All of the game's achievements, earned ones (from game/achievements.txt) first, with their dates. */
static void page_achievements(void) {
    int x = content_x(), w = content_w(), y = S_(BANNER_H + 54);
    int total;
    const RtAchievement *all = rt_achievements(&total);
    char earned_date[64][24] = {{0}};
    char path[OS_PATH];
    FILE *f = os_fopen(game_path(path, "achievements.txt"), "rb");
    if (f) {
        char ln[256];
        while (fgets(ln, sizeof ln, f)) {
            ln[strcspn(ln, "\r\n")] = 0;
            char *sp = strstr(ln, "  ");
            if (!sp) continue;
            for (int k = 0; k < total && k < 64; k++)
                if (!strcmp(sp + 2, all[k].id) && !earned_date[k][0])
                    snprintf(earned_date[k], sizeof earned_date[k], "%.*s", (int)(sp - ln), ln);
        }
        fclose(f);
    }
    int order[64], n = 0, got = 0;
    for (int k = 0; k < total && k < 64; k++) if (earned_date[k][0]) { order[n++] = k; got++; }
    for (int k = 0; k < total && k < 64; k++) if (!earned_date[k][0]) order[n++] = k;

    heading("Achievements");
    char head[64];
    snprintf(head, sizeof head, "%d of %d earned", got, total);
    text(head, f_body, C_DIM, x, S_(BANNER_H + 14), w, S_(32), DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
    rrect(x, y + S_(4), w, S_(6), S_(3), 0x34343C, 1);
    if (got) rrect(x, y + S_(4), w * got / total < S_(6) ? S_(6) : w * got / total, S_(6), S_(3), C_ACCENT, 1);
    text("Earned in this port as the game awards them. Ones earned on your phone stayed with Google Play.",
         f_small, C_DIM, x, y + S_(16), w - S_(140), S_(20), DT_SINGLELINE | DT_END_ELLIPSIS);
    button(H_OPEN_ICONS, "Icons folder", x + w - S_(130), y + S_(14), S_(130), S_(24), 1, 0);
    y += S_(44);
    int rh = S_(48), rows = 6, lh = rows * rh;
    ach_icons_load(all, total, S_(36));
    card(x, y, w, lh + S_(2), S_(6), 0x202026, C_BORDER);
    if (ach_scroll > n - rows) ach_scroll = n - rows;
    if (ach_scroll < 0) ach_scroll = 0;
    for (int i = 0; i < rows && ach_scroll + i < n; i++) {
        int k = order[ach_scroll + i], ry = y + S_(1) + i * rh, on = earned_date[k][0] != 0;
        if (i) fill(x + S_(12), ry, w - S_(24), 1, 0x2C2C34);
        if (ach_icon[k][0]) {   /* the player's own icon */
            blit(ach_icon[k][on ? 0 : 1], x + S_(8), ry + (rh - ach_icon_px) / 2, on ? 1.0f : 0.45f);
            if (on) {   /* small check badge on the corner */
                circle(x + S_(40), ry + rh / 2 + S_(13), S_(7), C_ACCENT);
                text("✓", f_small, 0xFFFFFF, x + S_(33), ry + rh / 2 + S_(6), S_(14), S_(14), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
        } else if (on) {
            circle(x + S_(26), ry + rh / 2, S_(11), C_ACCENT);
            text("✓", f_btn, 0xFFFFFF, x + S_(15), ry, S_(22), rh, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else {
            circle(x + S_(26), ry + rh / 2, S_(11), 0x34343C);
            circle(x + S_(26), ry + rh / 2, S_(4), 0x55555F);
        }
        text(all[k].title, f_card, on ? C_TEXT : C_DIM, x + S_(48), ry + S_(5), w - S_(200), S_(22), DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        text(all[k].description, f_small, on ? C_DIM : C_FAINT, x + S_(48), ry + S_(25), w - S_(64), S_(18), DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        if (on) text(earned_date[k], f_small, C_FAINT, x, ry + S_(5), w - S_(16), S_(22), DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
    }
    if (n > rows) {   /* scroll indicator */
        int th = lh * rows / n, ty = y + (lh - th) * ach_scroll / (n - rows);
        rrect(x + w - S_(7), ty + S_(4), S_(4), th - S_(8), S_(2), 0x4A4A54, 1);
    }
    hit(x, y, w, lh, H_LIST);   /* for the scroll wheel */
}

static void page_about(void) {
    int x = content_x(), w = content_w(), y = S_(BANNER_H + 16);
    text("Bean Dreams Recomp", f_head, C_TEXT, x, y, w, S_(32), DT_SINGLELINE | DT_VCENTER);
    text("Version " BDR_VER_STRING, f_body, C_DIM, x, y, w, S_(32), DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
    y += S_(42);
    const char *about =
        "An unofficial port of Bean Dreams for Android, made by static recompilation: the game's ARM64 code "
        "from your own APK is translated to C and compiled for this computer the first time you install it. "
        "No game code, levels, art or sound is included with this program (only the game's icon).";
    int hgt = text_height(about, f_body, w);
    text(about, f_body, C_TEXT, x, y, w, hgt, DT_WORDBREAK);
    y += hgt + S_(18);
    button(H_OPEN_GAME, "Game folder", x, y, S_(150), S_(32), 1, 0);
    button(H_OPEN_SHOTS, "Screenshots", x + S_(160), y, S_(150), S_(32), 1, 0);
    button(H_OPEN_LOG, "Log file", x + S_(320), y, S_(150), S_(32), 1, 0);
    button(H_OPEN_LICENSES, "Licenses", x + S_(480), y, S_(150), S_(32), 1, 0);
    y += S_(46);
    int grab = SDL_GetAtomicInt(&grabbing);
    button(H_RETITLE, grab ? "Refreshing banner…" : "Refresh banner art", x, y, S_(230), S_(32),
           rt_game_installed() && !rt_game_needs_rebuild() && !grab, 0);
    text("Takes the banner from the game's title screen again.", f_small, C_DIM, x + S_(246), y, w - S_(246), S_(32),
         DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    y += S_(46);
    {
        char st[200];
        update_status(st, sizeof st);
        int up = SDL_GetAtomicInt(&updating), chk = SDL_GetAtomicInt(&checking);
        if (upd.state == RT_UPDATE_AVAILABLE || up)
            button(H_UPDATE, up ? "Updating…" : "Update now", x, y, S_(230), S_(32), !up && !SDL_GetAtomicInt(&installing), 1);
        else
            button(H_CHECK_UPDATE, chk ? "Checking…" : "Check for updates", x, y, S_(230), S_(32), !chk, 0);
        text(st, f_small, C_DIM, x + S_(246), y, w - S_(246), S_(32), DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    }
    y += S_(52);
    note("Bean Dreams is © Kumobius. This project is not affiliated with or endorsed by Kumobius. "
         "Built with SDL3, LLVM/Clang, Python, FFmpeg, ANGLE and the Inter font.", y);
}

/* ------------------------------------------------------------ sidebar, footer, frame */

static void draw_sidebar(void) {
    int top = S_(BANNER_H), x = 0, w = S_(SIDE_W);
    fill(x, top, w, bb_h - top, C_SIDE);
    int y = top + S_(14), ih = S_(40);
    for (int p = 0; p < P_COUNT; p++) {
        int id = H_NAV + p;
        if (p == page) {
            rrect(x + S_(8), y, w - S_(16), ih, S_(6), 0x2A2A31, 1);
            rrect(x + S_(8), y + S_(10), S_(4), ih - S_(20), S_(2), C_ACCENT, 1);
        } else if (hover == id) {
            rrect(x + S_(8), y, w - S_(16), ih, S_(6), 0x202026, 1);
        }
        text(PAGE_NAMES[p], f_nav, p == page ? 0xFFFFFF : hover == id ? C_TEXT : C_DIM, x + S_(28), y, w - S_(36), ih,
             DT_SINGLELINE | DT_VCENTER);
        hit(x + S_(8), y, w - S_(16), ih, id);
        y += ih + S_(2);
    }
    /* PLAY + Save / Quit */
    int ready = rt_game_installed() && !rt_game_needs_rebuild() && !SDL_GetAtomicInt(&installing);
    int py = bb_h - S_(124), px = S_(20), pw = w - S_(40), ph = S_(58);
    Color pc = !ready ? 0x34343C : pressed == H_PLAY ? C_ACCENT_LO : hover == H_PLAY ? C_ACCENT_HI : C_ACCENT;
    if (ready) rrect(px, py + S_(3), pw, ph, S_(8), 0x000000, 0.35f);   /* shadow */
    rrect(px, py, pw, ph, S_(8), pc, 1);
    if (ready) rrect(px + S_(2), py + S_(2), pw - S_(4), ph / 2 - S_(2), S_(6), 0xFFFFFF, 0.08f);   /* sheen */
    text("PLAY", f_play, ready ? 0xFFFFFF : C_FAINT, px, py, pw, ph, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (ready) hit(px, py, pw, ph, H_PLAY);
    int by = py + ph + S_(12), bw = (pw - S_(10)) / 2;
    int d = dirty();
    card(px, by, bw, S_(30), S_(5), hover == H_SAVE && d ? C_PANEL_HI : C_PANEL, d ? C_ACCENT : C_BORDER);
    text("Save", f_btn, d ? C_TEXT : C_FAINT, px, by, bw, S_(30), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (d) hit(px, by, bw, S_(30), H_SAVE);
    button(H_QUIT, "Quit", px + bw + S_(10), by, bw, S_(30), 1, 0);
}

static void draw_footer(void) {
    int x = content_x(), y = bb_h - S_(40), h = S_(24);
    if (flash[0] && SDL_GetTicks() < flash_until) {
        int tw = text_width(flash, f_btn) + S_(28);
        rrect(x, y - S_(2), tw, h + S_(4), S_(6), C_OK, 1);
        text(flash, f_btn, C_TEXT, x, y - S_(2), tw, h + S_(4), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return;
    }
    const char *keys[][2] = {{"Enter", "Play"}, {"Esc", "Quit"}, {"Ctrl+S", "Save"}};
    for (int i = 0; i < 3; i++) {
        int kw = text_width(keys[i][0], f_key) + S_(14);
        rrect(x, y, kw, h, S_(4), 0x2C2C34, 1);
        text(keys[i][0], f_key, C_TEXT, x, y, kw, h, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        x += kw + S_(7);
        text(keys[i][1], f_small, C_DIM, x, y, S_(80), h, DT_SINGLELINE | DT_VCENTER);
        x += text_width(keys[i][1], f_small) + S_(22);
    }
    text(dirty() ? "Unsaved changes are saved when you press Play." : "Settings are saved when you press Play.",
         f_small, dirty() ? C_DIM : C_FAINT, x, y, bb_w - x - S_(24), h, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
}

static void paint(void) {
    int w, h;
    SDL_GetWindowSizeInPixels(win, &w, &h);
    bb_resize(w, h);
    n_hits = 0;
    fill(0, 0, bb_w, bb_h, C_BG);
    draw_banner();
    draw_sidebar();
    switch (page) {
    case P_PLAY: page_play(); break;
    case P_DISPLAY: page_display(); break;
    case P_GRAPHICS: page_graphics(); break;
    case P_GAMEPLAY: page_gameplay(); break;
    case P_CONTROLS: page_controls(); break;
    case P_SAVES: page_saves(); break;
    case P_ACHIEVEMENTS: page_achievements(); break;
    case P_ABOUT: page_about(); break;
    }
    draw_footer();
    draw_drop_list();
    SDL_UpdateTexture(tex, NULL, bb, bb_w * 4);
    SDL_RenderTexture(ren, tex, NULL, NULL);
    SDL_RenderPresent(ren);
}

/* ------------------------------------------------------------ actions */

static void start_install(const char *apk) {
    stop_title_grab();
    SDL_SetAtomicInt(&installing, 1);
    last_error[0] = 0;
    install_pct = 0;
    snprintf(install_msg, sizeof install_msg, "Starting…");
    page = P_PLAY;
    redraw();
    SDL_DetachThread(SDL_CreateThread(install_thread, "install", SDL_strdup(apk)));
}

static void SDLCALL file_chosen(void *userdata, const char *const *files, int filter) {
    if (files && files[0]) post(EV_FILE_CHOSEN, 0, SDL_strdup(files[0]));
}

static void choose_apk(void) {
    if (rt_game_installed() && rt_game_needs_rebuild()) {
        char apk[OS_PATH];
        if (os_exists(game_path(apk, "bean-dreams.apk"))) { start_install(apk); return; }
    }
    static const SDL_DialogFileFilter filters[] = {{"Android package (*.apk)", "apk"}, {"All files", "*"}};
    SDL_ShowOpenFileDialog(file_chosen, NULL, win, filters, 2, NULL, false);
}

static void set_volume_from_x(int mx) {
    Hit r = hit_rect(H_SLIDER);
    int sx = r.x0 + S_(10), sw = (r.x1 - r.x0) - S_(20);
    int v = (int)lroundf((mx - sx) * 100.0f / (sw ? sw : 1));
    opt.volume = v < 0 ? 0 : v > 100 ? 100 : v;
    redraw();
}

static void set_edit_focus(int on) {
    if (on == edit_focus) return;
    edit_focus = on;
    if (on) SDL_StartTextInput(win); else SDL_StopTextInput(win);
    redraw();
}

static void start_capture(int a, int col) {
    capturing = a;
    capture_col = col;
    set_edit_focus(0);
    redraw();
}

static void end_capture(void) {
    capturing = -1;
    redraw();
}

static char *cell_value(int a, int col) { return col == 0 ? opt.key1[a] : col == 1 ? opt.key2[a] : opt.pad[a]; }

static int confirm_quit(void) {
    if (SDL_GetAtomicInt(&updating)) { inform("Bean Dreams Recomp", "An update is being installed. Please wait until it finishes.", 0); return 0; }
    if (SDL_GetAtomicInt(&installing) && ask("Bean Dreams Recomp", "The game is still being installed. Quit anyway?", 0) != 1)
        return 0;
    if (dirty()) {
        int r = ask("Bean Dreams Recomp", "Save your changes to the settings?", 1);
        if (r < 0) return 0;
        if (r == 1) save_settings();
    }
    return 1;
}

static void quit(void) { stop_title_grab(); running = 0; }

static void play(void) {
    if (!rt_game_installed() || rt_game_needs_rebuild() || SDL_GetAtomicInt(&installing) || SDL_GetAtomicInt(&updating)) return;
    save_settings();
    play_requested = 1;
    quit();
}

static void click(int id, int mx) {
    if (drop_open >= 0) {   /* an open list takes the click */
        if (id >= H_DROP_ITEM && id < H_DROP_ITEM + 64) drop_set(drop_open, id - H_DROP_ITEM);
        drop_open = -1;
        redraw();
        return;
    }
    if (id != H_EDIT) set_edit_focus(0);
    if (id >= H_NAV && id < H_NAV + P_COUNT) { page = id - H_NAV; end_capture(); if (page == P_SAVES) saves_reload(); }
    else if (id == H_PLAY) play();
    else if (id == H_SAVE) { save_settings(); say("Settings saved"); }
    else if (id == H_QUIT) { if (confirm_quit()) quit(); }
    else if (id == H_INSTALL) choose_apk();
    else if (id == H_SHORTCUT) say(rt_make_shortcut(NULL) ?
#ifdef _WIN32
        "Shortcut created on your desktop"
#else
        "Added to your applications menu"
#endif
        : "The shortcut could not be created");
    else if (id == H_EDIT) set_edit_focus(1);
    else if (id >= H_DROP && id < H_DROP + D_COUNT) {
        Hit r = hit_rect(id);
        drop_open = id - H_DROP;
        drop_x = r.x0; drop_y = r.y0; drop_w = r.x1 - r.x0;
    }
    else if (id >= H_TOGGLE && id < H_TOGGLE + T_COUNT) { int *p = toggle_ptr(id - H_TOGGLE); *p = !*p; }
    else if (id == H_SLIDER) { slider_drag = 1; set_volume_from_x(mx); }
    else if (id >= H_CELL && id < H_CELL + ACT_COUNT * 3) start_capture((id - H_CELL) / 3, (id - H_CELL) % 3);
    else if (id == H_DEFAULTS) {
        for (int a = 0; a < ACT_COUNT; a++) {
            snprintf(opt.key1[a], 32, "%s", rt_actions[a].key1);
            snprintf(opt.key2[a], 32, "%s", rt_actions[a].key2);
            snprintf(opt.pad[a], 32, "%s", rt_actions[a].pad);
        }
    }
    else if (id >= H_LIST && id < H_LIST + 16 && page == P_SAVES) saves_sel = saves_scroll + (id - H_LIST);
    else if (id == H_RESTORE && saves_sel >= 0) {
        char q[256];
        snprintf(q, sizeof q, "Restore the backup from %s?\n\nYour current save is backed up first.", saves_names[saves_sel]);
        if (ask("Saves", q, 0) == 1) {
            say(rt_saves_restore(saves_names[saves_sel]) ? "Backup restored" : "The backup could not be restored");
            saves_reload();
            saves_sel = -1;
        }
    }
    else if (id == H_BACKUP) { rt_saves_backup(0); saves_reload(); say("Backed up"); }
    else if (id == H_FOLDER) { char p[OS_PATH]; os_open_folder(game_path(p, "save-backups")); }
    else if (id == H_OPEN_GAME) os_open_folder(os_game_dir());
    else if (id == H_OPEN_SHOTS) { char p[OS_PATH]; os_open_folder(os_join(p, sizeof p, os_data_dir(), "screenshots", NULL)); }
    else if (id == H_OPEN_ICONS) {   /* create it if needed, open it, and pick up new icons */
        char p[OS_PATH];
        os_join(p, sizeof p, os_game_dir(), "achievement-icons", NULL);
        os_mkdir(os_game_dir());
        os_mkdir(p);
        os_open_folder(p);
        ach_icons_free();
    }
    else if (id == H_OPEN_LOG) {
        char p[OS_PATH];
        if (os_exists(game_path(p, "bdr_runtime.log"))) os_open_file(p); else say("No log yet: it is written when you play");
    }
    else if (id == H_OPEN_LICENSES) {
        char p[OS_PATH];
        if (os_exists(os_join(p, sizeof p, os_exe_dir(), "licenses", NULL))) os_open_folder(p); else say("No licenses folder in this build");
    }
    else if (id == H_RETITLE) start_title_grab();
    else if (id == H_UPDATE) start_update();
    else if (id == H_CHECK_UPDATE) start_update_check();
    redraw();
}

/* ------------------------------------------------------------ window */

static void on_scale(void) {
    density = SDL_GetWindowPixelDensity(win);
    K = SDL_GetWindowDisplayScale(win);
    if (K <= 0) K = 1;
    make_fonts();
    if (banner) { rt_image_free(banner); banner = NULL; }
    redraw();
}

static void on_key(const SDL_KeyboardEvent *k) {
    if (capturing >= 0) {
        if (k->key == SDLK_ESCAPE && !(k->mod & SDL_KMOD_SHIFT)) { end_capture(); return; }
        if (capture_col == 2) return;   /* waiting for a controller button */
        const char *name = SDL_GetKeyName(k->key);
        if (name && *name) { snprintf(cell_value(capturing, capture_col), 32, "%s", name); end_capture(); }
        return;
    }
    if (drop_open >= 0) {
        int n = drop_count(drop_open), cur = drop_get(drop_open);
        if (k->key == SDLK_ESCAPE || k->key == SDLK_RETURN) drop_open = -1;
        else if (k->key == SDLK_DOWN && cur < n - 1) drop_set(drop_open, cur + 1);
        else if (k->key == SDLK_UP && cur > 0) drop_set(drop_open, cur - 1);
        redraw();
        return;
    }
    if (edit_focus) {
        size_t n = strlen(opt.discord_id);
        if (k->key == SDLK_BACKSPACE && n) {
            do n--; while (n && ((unsigned char)opt.discord_id[n] & 0xC0) == 0x80);
            opt.discord_id[n] = 0;
        } else if (k->key == SDLK_V && (k->mod & SDL_KMOD_CTRL)) {
            char *clip = SDL_GetClipboardText();
            if (clip) {
                size_t len = strlen(opt.discord_id);
                for (const char *c = clip; *c && len < sizeof opt.discord_id - 1; c++)
                    if (*c != '\r' && *c != '\n' && *c != ' ') opt.discord_id[len++] = *c;
                opt.discord_id[len] = 0;
                SDL_free(clip);
            }
        } else if (k->key == SDLK_RETURN || k->key == SDLK_ESCAPE || k->key == SDLK_TAB) set_edit_focus(0);
        redraw();
        return;
    }
    if (k->key == SDLK_RETURN && !(k->mod & SDL_KMOD_ALT)) play();
    else if (k->key == SDLK_ESCAPE) { if (confirm_quit()) quit(); }
    else if (k->key == SDLK_S && (k->mod & SDL_KMOD_CTRL)) { save_settings(); say("Settings saved"); }
    else if (k->key == SDLK_DOWN || k->key == SDLK_UP) {
        page = (page + (k->key == SDLK_DOWN ? 1 : P_COUNT - 1)) % P_COUNT;
        if (page == P_SAVES) saves_reload();
        redraw();
    }
}

static void on_user_event(const SDL_UserEvent *u) {
    switch (u->type - ev_base) {
    case EV_PROGRESS:
        install_pct = u->code;
        snprintf(install_msg, sizeof install_msg, "%s", (const char *)u->data1);
        SDL_free(u->data1);
        break;
    case EV_INSTALL_DONE:
        SDL_SetAtomicInt(&installing, 0);
        /* remember the last install error until an install succeeds */
        rt_settings_set_string("launcher", "last_error", u->code ? last_error : NULL);
        if (!u->code) {
            char p[OS_PATH];
            os_remove(game_path(p, "icon.png"));    /* a new APK: new icon, new art */
            rt_game_icon_extract();
            load_icon();
            start_title_grab();
        } else {
            inform("Installation failed", last_error, 1);
        }
        break;
    case EV_TITLE_DONE: load_title_art(); break;
    case EV_CHECK_DONE:
        upd = *(RtUpdate *)u->data1;
        SDL_free(u->data1);
        SDL_SetAtomicInt(&checking, 0);
        break;
    case EV_UPDATE_PROGRESS: update_pct = u->code; break;
    case EV_UPDATE_DONE:
        SDL_SetAtomicInt(&updating, 0);
        if (u->code) {   /* restart into the new version */
            const char *argv[] = {os_exe_path(), NULL};
            os_spawn(argv, os_exe_dir());
            quit();
            return;
        }
        inform("Update failed", update_err[0] ? update_err : "The update failed.", 1);
        break;
    case EV_FILE_CHOSEN:
        if (!SDL_GetAtomicInt(&installing)) start_install(u->data1);
        SDL_free(u->data1);
        break;
    }
    redraw();
}

static void handle(const SDL_Event *e) {
    if (e->type >= ev_base && e->type < ev_base + 16) { on_user_event(&e->user); return; }
    switch (e->type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        if (confirm_quit()) quit();
        break;
    case SDL_EVENT_WINDOW_EXPOSED: redraw(); break;
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: on_scale(); break;
    case SDL_EVENT_MOUSE_MOTION: {
        int x = (int)(e->motion.x * density), y = (int)(e->motion.y * density);
        if (slider_drag) { set_volume_from_x(x); break; }
        int id = hit_at(x, y);
        if (id == H_DROP_BACKDROP) id = 0;
        if (id != hover) { hover = id; redraw(); }
        static SDL_Cursor *hand, *arrow;
        if (!hand) { hand = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER); arrow = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT); }
        SDL_SetCursor(hover ? hand : arrow);
        break;
    }
    case SDL_EVENT_WINDOW_MOUSE_LEAVE: if (hover && !slider_drag) { hover = 0; redraw(); } break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        int x = (int)(e->button.x * density), y = (int)(e->button.y * density);
        int id = hit_at(x, y);
        if (e->button.button == SDL_BUTTON_RIGHT) {
            if (id >= H_CELL && id < H_CELL + ACT_COUNT * 3) { cell_value((id - H_CELL) / 3, (id - H_CELL) % 3)[0] = 0; end_capture(); }
            break;
        }
        if (e->button.button != SDL_BUTTON_LEFT) break;
        if (capturing >= 0 && !(id >= H_CELL && id < H_CELL + ACT_COUNT * 3)) end_capture();
        if (e->button.clicks == 2 && id >= H_LIST && id < H_LIST + 16 && page == P_SAVES) { click(id, x); click(H_RESTORE, x); break; }
        if (id == H_SLIDER && drop_open < 0) { click(id, x); break; }
        pressed = id;
        redraw();
        break;
    }
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (e->button.button != SDL_BUTTON_LEFT) break;
        if (slider_drag) { slider_drag = 0; redraw(); break; }
        int x = (int)(e->button.x * density), y = (int)(e->button.y * density);
        int id = hit_at(x, y), was = pressed;
        pressed = 0;
        if (id && id == was) click(id, x);
        else if (drop_open >= 0 && !id) click(H_DROP_BACKDROP, x);
        else redraw();
        break;
    }
    case SDL_EVENT_MOUSE_WHEEL: {
        int d = e->wheel.y > 0 ? -1 : 1;
        if (page == P_SAVES) saves_scroll += d;
        else if (page == P_ACHIEVEMENTS) ach_scroll += d;
        redraw();
        break;
    }
    case SDL_EVENT_KEY_DOWN: on_key(&e->key); break;
    case SDL_EVENT_TEXT_INPUT:
        if (edit_focus) {
            size_t len = strlen(opt.discord_id);
            snprintf(opt.discord_id + len, sizeof opt.discord_id - len, "%s", e->text.text);
            redraw();
        }
        break;
    case SDL_EVENT_GAMEPAD_ADDED: {
        SDL_Gamepad *gp = SDL_OpenGamepad(e->gdevice.which);
        if (gp) { pad_ps = rt_pad_is_playstation(SDL_GetGamepadType(gp)); redraw(); }
        break;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        if (pad_ps != rt_pad_is_playstation(SDL_GetGamepadTypeForID(e->gbutton.which))) {
            pad_ps = !pad_ps;
            redraw();
        }
        if (capturing >= 0 && capture_col == 2) {
            const char *n = SDL_GetGamepadStringForButton((SDL_GamepadButton)e->gbutton.button);
            if (n) { snprintf(opt.pad[capturing], 32, "%s", n); end_capture(); }
        }
        break;
    case SDL_EVENT_DROP_FILE:
        if (e->drop.data && !SDL_GetAtomicInt(&installing)) start_install(e->drop.data);
        break;
    }
}

/* Returns 1 if the player pressed Play. */
int rt_launcher_run(void) {
    SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON, "1");        /* the exe's icon on Windows */
    SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON_SMALL, "1");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 0;
    }
    ev_base = SDL_RegisterEvents(16);
    opt = opt_saved = rt_settings_load();

    /* the window's size in layout units times the display's content scale */
    SDL_DisplayID disp = SDL_GetPrimaryDisplay();
    float cs = SDL_GetDisplayContentScale(disp);
    if (cs <= 0) cs = 1;
    win = SDL_CreateWindow("Bean Dreams", (int)(WIN_W * cs), (int)(WIN_H * cs), SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN);
    if (!win) { fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError()); SDL_Quit(); return 0; }
    ren = SDL_CreateRenderer(win, NULL);
    os_window_dark_titlebar(win);
    on_scale();
    SDL_SetWindowPosition(win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);

    if (!rt_game_installed()) {
        char prev[400];
        rt_settings_get_string("launcher", "last_error", "", prev, sizeof prev);
        if (prev[0]) snprintf(last_error, sizeof last_error, "The last install failed: %s", prev);
    }
    load_icon();
    load_title_art();
    if (!title_src) start_title_grab();
    rt_update_cleanup();
    start_update_check();
    saves_reload();

    SDL_ShowWindow(win);
    running = 1;
    need_redraw = 1;
    while (running) {
        SDL_Event e;
        int got = SDL_WaitEventTimeout(&e, flash[0] ? 250 : 1000);
        if (got) {
            handle(&e);
            while (running && SDL_PollEvent(&e)) handle(&e);
        }
        if (flash[0] && SDL_GetTicks() >= flash_until) { flash[0] = 0; redraw(); }
        if (running && need_redraw) { need_redraw = 0; paint(); }
    }
    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return play_requested;
}
