/* Launcher: install the game from the player's APK, settings, saves, achievements, play.
 *
 * The window is drawn by hand into a 32-bit back buffer (dark theme, a banner made from the game's own
 * title screen, a sidebar of pages). The banner art and the window icon come from the player's
 * installed copy (game\cache\launcher_title.png, game\icon.png); nothing from the game is shipped.
 *
 * Folder layout next to the executable:
 *   game\        installed game (bean-dreams.apk, libKumoGame.so, bdr_game.dll, install.json, save\,
 *                save-backups\, achievements.txt, levels.tsv, icon.png, cache\)
 *   screenshots\ screenshots taken in the game
 *   sdk\         runtime import library + header for compiling the game
 *   toolchain\   bundled llvm-mingw         (or env BDR_TOOLCHAIN)
 *   python\      bundled embeddable Python  (or env BDR_PYTHON)
 *   translator\  recomp + tools scripts     (or env BDR_TRANSLATOR = repository root)
 *   bdr_settings.ini
 */
#define UNICODE
#define _UNICODE
#define WINVER 0x0A00          /* Windows 10: per-monitor DPI APIs */
#define _WIN32_WINNT 0x0A00
#include "rt.h"
#include "version.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <SDL3/SDL.h>

#define WM_APP_PROGRESS (WM_APP + 1)
#define WM_APP_FINISHED (WM_APP + 2)
#define WM_APP_TITLE    (WM_APP + 3)
#define WM_APP_UPDATE   (WM_APP + 4)   /* wp: 0 check finished, 1 progress, 2 update finished (lp: ok) */

static HWND wnd;
static float K = 1.0f;   /* DPI scale */
static wchar_t exe_dir[MAX_PATH], game_dir[MAX_PATH], settings_path[MAX_PATH];
static volatile LONG installing;
static wchar_t last_error[512];
static int play_requested;

/* ------------------------------------------------------------ paths & install state */

void rt_paths_init(void) {
    GetModuleFileNameW(NULL, exe_dir, MAX_PATH);
    wchar_t *slash = wcsrchr(exe_dir, L'\\');
    if (slash) *slash = 0;
    swprintf(game_dir, MAX_PATH, L"%ls\\game", exe_dir);
    swprintf(settings_path, MAX_PATH, L"%ls\\bdr_settings.ini", exe_dir);
    rt_settings_path(settings_path);
}

const wchar_t *rt_exe_dir(void) { return exe_dir; }
const wchar_t *rt_game_dir(void) { return game_dir; }

static int exists(const wchar_t *p) { return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES; }

int rt_game_installed(void) {
    wchar_t p[MAX_PATH], d[MAX_PATH];
    swprintf(p, MAX_PATH, L"%ls\\install.json", game_dir);
    swprintf(d, MAX_PATH, L"%ls\\bdr_game.dll", game_dir);
    return exists(p) && exists(d);
}

int rt_game_needs_rebuild(void) {
    wchar_t p[MAX_PATH];
    swprintf(p, MAX_PATH, L"%ls\\install.json", game_dir);
    FILE *f = _wfopen(p, L"rb");
    if (!f) return 0;
    char buf[2048] = {0};
    fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    const char *v = strstr(buf, "\"translator_version\"");
    int ver = v ? atoi(strchr(v, ':') + 1) : 0;
    return ver != BDR_TRANSLATOR_VERSION;
}

/* ------------------------------------------------------------ tool locations, child processes */

static void tool_path(wchar_t *out, const wchar_t *bundled_rel, const wchar_t *env, const wchar_t *env_suffix) {
    swprintf(out, MAX_PATH, L"%ls\\%ls", exe_dir, bundled_rel);
    if (exists(out)) return;
    wchar_t e[MAX_PATH];
    if (GetEnvironmentVariableW(env, e, MAX_PATH)) swprintf(out, MAX_PATH, L"%ls%ls", e, env_suffix);
}

static void post_progress(int pct, const char *msg) {
    if (!wnd) { printf("%3d%% %s\n", pct, msg); fflush(stdout); return; }   /* --install (no window) */
    wchar_t *w = malloc(512 * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, msg, -1, w, 512);
    PostMessageW(wnd, WM_APP_PROGRESS, (WPARAM)pct, (LPARAM)w);
}

/* Run a translator script with the bundled Python; progress lines "@@ <pct> <msg>" are forwarded.
 * Returns the exit code; on failure last_error holds the reason. */
static DWORD run_script(const wchar_t *script_rel, const wchar_t *args, const wchar_t *log_name) {
    wchar_t python[MAX_PATH], script[MAX_PATH], cmd[4096], logpath[MAX_PATH], rel[MAX_PATH];
    tool_path(python, L"python\\python.exe", L"BDR_PYTHON", L"");
    swprintf(rel, MAX_PATH, L"translator\\tools\\%ls", script_rel);
    wchar_t suffix[MAX_PATH];
    swprintf(suffix, MAX_PATH, L"\\tools\\%ls", script_rel);
    tool_path(script, rel, L"BDR_TRANSLATOR", suffix);
    CreateDirectoryW(game_dir, NULL);
    swprintf(cmd, 4096, L"\"%ls\" -I -u \"%ls\" %ls", python, script, args);
    swprintf(logpath, MAX_PATH, L"%ls\\%ls", game_dir, log_name);
    FILE *log = _wfopen(logpath, L"w");
    if (log) fwprintf(log, L"%ls\n", cmd);

    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE rd, wr;
    CreatePipe(&rd, &wr, &sa, 0);
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = {sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi;
    int ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, exe_dir, &si, &pi);
    CloseHandle(wr);
    DWORD code = 1;
    last_error[0] = 0;
    if (!ok) {
        swprintf(last_error, 512, L"Could not start %ls.", python);
    } else {
        char buf[4096], line[4096];
        size_t ll = 0;
        DWORD n;
        while (ReadFile(rd, buf, sizeof buf, &n, NULL) && n) {
            for (DWORD i = 0; i < n; i++) {
                if (buf[i] == '\r') continue;
                if (buf[i] != '\n' && ll < sizeof line - 1) { line[ll++] = buf[i]; continue; }
                line[ll] = 0;
                ll = 0;
                if (log) { fprintf(log, "%s\n", line); fflush(log); }
                if (!strncmp(line, "@@error ", 8)) MultiByteToWideChar(CP_UTF8, 0, line + 8, -1, last_error, 512);
                else if (!strncmp(line, "@@ ", 3)) {
                    char *msg = NULL;
                    int pct = (int)strtol(line + 3, &msg, 10);
                    post_progress(pct, msg && *msg ? msg + 1 : "");
                }
            }
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        if (code && !last_error[0]) swprintf(last_error, 512, L"The script stopped with an error (see game\\%ls).", log_name);
    }
    CloseHandle(rd);
    if (log) fclose(log);
    return code;
}

static DWORD WINAPI install_thread(LPVOID param) {
    wchar_t *apk = param, args[4096], toolchain[MAX_PATH];
    tool_path(toolchain, L"toolchain", L"BDR_TOOLCHAIN", L"");
    swprintf(args, 4096, L"\"%ls\" --game \"%ls\" --toolchain \"%ls\" --sdk \"%ls\\sdk\"", apk, game_dir, toolchain, exe_dir);
    DWORD code = run_script(L"install_game.py", args, L"install.log");
    free(apk);
    if (wnd) PostMessageW(wnd, WM_APP_FINISHED, code, 0);
    else if (code) printf("install failed: %ls\n", last_error);
    return code;
}

/* --install APK: run the same installer as the launcher button, without a window (for testing). */
int rt_install_cli(const wchar_t *apk) { return (int)install_thread(_wcsdup(apk)); }

/* ------------------------------------------------------------ title art (runs the game hidden) */

static HANDLE grab_process;
static volatile LONG grabbing;

static void title_art_path(wchar_t *out) { swprintf(out, MAX_PATH, L"%ls\\cache\\launcher_title.png", game_dir); }

static DWORD WINAPI grab_thread(LPVOID unused) {
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 32];
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    swprintf(cmd, MAX_PATH + 32, L"\"%ls\" --grab-title", exe);
    DWORD code = 1;
    for (int attempt = 0; attempt < 2; attempt++) {   /* a new save first plays the intro: retry once */
        STARTUPINFOW si = {sizeof si};
        PROCESS_INFORMATION pi;
        if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, exe_dir, &si, &pi)) break;
        CloseHandle(pi.hThread);
        grab_process = pi.hProcess;
        WaitForSingleObject(pi.hProcess, 120000);
        GetExitCodeProcess(pi.hProcess, &code);
        if (code == STILL_ACTIVE) TerminateProcess(pi.hProcess, 1);
        grab_process = NULL;
        CloseHandle(pi.hProcess);
        if (code != 3) break;
    }
    InterlockedExchange(&grabbing, 0);
    if (wnd) PostMessageW(wnd, WM_APP_TITLE, code, 0);
    return 0;
}

static void start_title_grab(void) {
    if (!rt_game_installed() || rt_game_needs_rebuild() || InterlockedCompareExchange(&grabbing, 1, 0)) return;
    CloseHandle(CreateThread(NULL, 0, grab_thread, NULL, 0, NULL));
}

static void stop_title_grab(void) {
    HANDLE h = grab_process;
    if (h) TerminateProcess(h, 1);
}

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

static HDC bb_dc;
static HBITMAP bb_bmp;
static uint32_t *bb;     /* 0x00RRGGBB per pixel */
static int bb_w, bb_h;
static HFONT f_body, f_small, f_nav, f_head, f_card, f_play, f_btn, f_big, f_key;

static int S_(float v) { return (int)lroundf(v * K); }

static void bb_resize(int w, int h) {
    if (w == bb_w && h == bb_h && bb_bmp) return;
    if (bb_bmp) DeleteObject(bb_bmp);
    if (!bb_dc) bb_dc = CreateCompatibleDC(NULL);
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bb_bmp = CreateDIBSection(bb_dc, &bi, DIB_RGB_COLORS, (void **)&bb, NULL, 0);
    SelectObject(bb_dc, bb_bmp);
    bb_w = w;
    bb_h = h;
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
    GdiFlush();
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
    GdiFlush();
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

static void text(const wchar_t *s, HFONT f, Color c, int x, int y, int w, int h, UINT flags) {
    SelectObject(bb_dc, f);
    SetBkMode(bb_dc, TRANSPARENT);
    SetTextColor(bb_dc, RGB((c >> 16) & 255, (c >> 8) & 255, c & 255));
    RECT r = {x, y, x + w, y + h};
    DrawTextW(bb_dc, s, -1, &r, flags | DT_NOPREFIX);
}

static int text_width(const wchar_t *s, HFONT f) {
    SelectObject(bb_dc, f);
    RECT r = {0, 0, 10000, 1000};
    DrawTextW(bb_dc, s, -1, &r, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    return r.right;
}

static int text_height(const wchar_t *s, HFONT f, int w) {
    SelectObject(bb_dc, f);
    RECT r = {0, 0, w, 1000};
    DrawTextW(bb_dc, s, -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    return r.bottom;
}

static HFONT make_font(int px, int weight) {
    return CreateFontW(-S_(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
}

static void make_fonts(void) {
    HFONT *all[] = {&f_body, &f_small, &f_nav, &f_head, &f_card, &f_play, &f_btn, &f_big, &f_key};
    for (unsigned i = 0; i < sizeof all / sizeof *all; i++) if (*all[i]) DeleteObject(*all[i]);
    f_body = make_font(15, FW_NORMAL);
    f_small = make_font(13, FW_NORMAL);
    f_nav = make_font(16, FW_SEMIBOLD);
    f_head = make_font(22, FW_SEMIBOLD);
    f_card = make_font(16, FW_SEMIBOLD);
    f_play = make_font(30, FW_BOLD);
    f_btn = make_font(14, FW_SEMIBOLD);
    f_big = make_font(40, FW_BOLD);
    f_key = make_font(13, FW_SEMIBOLD);
}

/* ------------------------------------------------------------ hit testing */

enum {
    H_NONE, H_NAV, H_PLAY = 20, H_SAVE, H_QUIT, H_INSTALL, H_SHORTCUT,
    H_DROP = 40, H_TOGGLE = 80, H_SLIDER = 120, H_CELL = 140, H_DEFAULTS = 200, H_LIST = 210,
    H_RESTORE = 300, H_BACKUP, H_FOLDER, H_OPEN_GAME, H_OPEN_SHOTS, H_OPEN_LOG, H_OPEN_LICENSES, H_RETITLE, H_UPDATE, H_CHECK_UPDATE,
};
typedef struct { RECT r; int id; } Hit;
static Hit hits[160];
static int n_hits, hover, pressed;

static void hit(int x, int y, int w, int h, int id) {
    if (n_hits < (int)(sizeof hits / sizeof *hits)) hits[n_hits++] = (Hit){{x, y, x + w, y + h}, id};
}

static int hit_at(int x, int y) {
    for (int i = n_hits - 1; i >= 0; i--) {
        POINT p = {x, y};
        if (PtInRect(&hits[i].r, p)) return hits[i].id;
    }
    return H_NONE;
}

static RECT hit_rect(int id) {
    for (int i = 0; i < n_hits; i++) if (hits[i].id == id) return hits[i].r;
    return (RECT){0};
}

/* ------------------------------------------------------------ state */

enum { P_PLAY, P_DISPLAY, P_GRAPHICS, P_GAMEPLAY, P_CONTROLS, P_SAVES, P_ACHIEVEMENTS, P_ABOUT, P_COUNT };
static const wchar_t *PAGE_NAMES[P_COUNT] = {L"Play", L"Display", L"Graphics", L"Gameplay", L"Controls", L"Saves",
                                             L"Achievements", L"About"};
static int page;
static RtSettings opt, opt_saved;
static int install_pct;
static wchar_t install_msg[512];
static RtImage32 *title_src, *banner, *icon_img, *icon_small;
static int banner_w, banner_h;
static HWND discord_edit;
static HBRUSH edit_brush;
static int capturing = -1, capture_col;   /* controls: action row and column (0 key, 1 key 2, 2 pad) */
static int sdl_pad_ready;
static int slider_drag;
static int saves_sel = -1, saves_scroll, ach_scroll;
static wchar_t saves_names[64][64];
static int saves_count;
static char flash[128];
static ULONGLONG flash_until;

static int dirty(void) { return memcmp(&opt, &opt_saved, sizeof opt) != 0; }
static void save_settings(void) { rt_settings_save(&opt); opt_saved = opt; }
static void redraw(void) { InvalidateRect(wnd, NULL, FALSE); }
static void say(const char *msg) { snprintf(flash, sizeof flash, "%s", msg); flash_until = GetTickCount64() + 3500; SetTimer(wnd, 2, 3600, NULL); redraw(); }

static const struct { int w, h; const wchar_t *label; } SIZES[] = {
    {1280, 720, L"1280 \x00d7 720"}, {1600, 900, L"1600 \x00d7 900"}, {1920, 1080, L"1920 \x00d7 1080"},
    {2560, 1080, L"2560 \x00d7 1080 (21:9)"}, {2560, 1440, L"2560 \x00d7 1440"}, {3440, 1440, L"3440 \x00d7 1440 (21:9)"},
    {3840, 1080, L"3840 \x00d7 1080 (32:9)"}, {3840, 2160, L"3840 \x00d7 2160"},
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
static void drop_label(int d, int i, wchar_t *out) {
    static const wchar_t *R[] = {L"Automatic", L"Driver OpenGL ES", L"ANGLE (Direct3D 11)"};
    static const wchar_t *M[] = {L"Off", L"2\x00d7 MSAA", L"4\x00d7 MSAA", L"8\x00d7 MSAA"};
    static const wchar_t *F[] = {L"Smooth", L"Crisp pixels"};
    static const wchar_t *B[] = {L"Off", L"Keep 5", L"Keep 10", L"Keep 20"};
    switch (d) {
    case D_SIZE: wcscpy(out, SIZES[i].label); break;
    case D_RENDERER: wcscpy(out, R[i]); break;
    case D_MSAA: wcscpy(out, M[i]); break;
    case D_SCALE: swprintf(out, 32, L"%d%%", SCALES[i]); break;
    case D_FILTER: wcscpy(out, F[i]); break;
    case D_BACKUPS: wcscpy(out, B[i]); break;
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

static void button(int id, const wchar_t *label, int x, int y, int w, int h, int enabled, int accent) {
    Color fillc = accent ? (hover == id ? C_ACCENT_HI : C_ACCENT) : (hover == id && enabled ? C_PANEL_HI : C_PANEL);
    if (!enabled) fillc = accent ? 0x34343C : 0x232329;
    if (pressed == id && enabled) fillc = accent ? C_ACCENT_LO : C_BORDER;
    card(x, y, w, h, S_(5), fillc, accent ? fillc : C_BORDER);
    text(label, f_btn, enabled ? (accent ? 0xFFFFFF : C_TEXT) : C_FAINT, x, y, w, h, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (enabled) hit(x, y, w, h, id);
}

static void label_row(const wchar_t *label, const wchar_t *help, int y) {
    int x = content_x();
    text(label, f_body, C_TEXT, x, y, S_(250), S_(22), DT_SINGLELINE | DT_VCENTER);
    if (help) text(help, f_small, C_DIM, x, y + S_(22), S_(250), S_(18), DT_SINGLELINE | DT_END_ELLIPSIS);
}

static void dropdown(int d, int x, int y, int w, int enabled) {
    int id = H_DROP + d, h = S_(32);
    card(x, y, w, h, S_(5), enabled && hover == id ? C_PANEL_HI : C_PANEL, C_BORDER);
    wchar_t s[64];
    drop_label(d, drop_get(d), s);
    text(s, f_body, enabled ? C_TEXT : C_FAINT, x + S_(12), y, w - S_(40), h, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    /* chevron */
    int cx = x + w - S_(18), cy = y + h / 2;
    for (int i = 0; i < S_(5); i++) fill(cx - S_(5) + i, cy - S_(2) + i, 1 + S_(1), 1 + S_(1), enabled ? C_DIM : C_FAINT),
                                   fill(cx + S_(4) - i, cy - S_(2) + i, 1 + S_(1), 1 + S_(1), enabled ? C_DIM : C_FAINT);
    if (enabled) hit(x, y, w, h, id);
}

static void toggle(int t, int x, int y) {
    int id = H_TOGGLE + t, on = *toggle_ptr(t), w = S_(44), h = S_(24);
    rrect(x, y, w, h, h / 2.0f, on ? (hover == id ? C_ACCENT_HI : C_ACCENT) : (hover == id ? 0x4A4A54 : 0x3E3E48), 1);
    circle(on ? x + w - h / 2 : x + h / 2, y + h / 2, h / 2.0f - S_(3), 0xFFFFFF);
    hit(x, y, w, h, id);
}

static void setting_toggle(int t, const wchar_t *label, const wchar_t *help, int y) {
    label_row(label, help, y);
    toggle(t, content_x() + S_(300), y + S_(4));
}

static void setting_drop(int d, const wchar_t *label, const wchar_t *help, int y, int enabled) {
    label_row(label, help, y);
    dropdown(d, content_x() + S_(300), y, S_(300), enabled);
}

static void note(const wchar_t *s, int y) {
    text(s, f_small, C_DIM, content_x(), y, content_w(), S_(60), DT_WORDBREAK);
}

static void heading(const wchar_t *s) {
    text(s, f_head, C_TEXT, content_x(), S_(BANNER_H + 14), content_w(), S_(32), DT_SINGLELINE | DT_VCENTER);
}

/* ------------------------------------------------------------ banner */

static void load_title_art(void) {
    if (title_src) { rt_image_free(title_src); title_src = NULL; }
    if (banner) { rt_image_free(banner); banner = NULL; }
    wchar_t p[MAX_PATH];
    title_art_path(p);
    if (exists(p)) title_src = rt_image_load(p);
}

static void load_icon(void) {
    if (icon_img) { rt_image_free(icon_img); icon_img = NULL; }
    if (icon_small) { rt_image_free(icon_small); icon_small = NULL; }
    if (!rt_game_installed()) return;
    icon_img = rt_game_icon();
    if (!icon_img) return;
    HICON big = rt_image_icon(icon_img, GetSystemMetrics(SM_CXICON));
    HICON sm = rt_image_icon(icon_img, GetSystemMetrics(SM_CXSMICON));
    HICON ob = (HICON)SendMessageW(wnd, WM_SETICON, ICON_BIG, (LPARAM)big);
    HICON os = (HICON)SendMessageW(wnd, WM_SETICON, ICON_SMALL, (LPARAM)sm);
    (void)ob; (void)os;   /* the class icons are shared; ones we made earlier are left to process exit */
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
        GdiFlush();
        for (int y = 0; y < h; y++) {
            float t = (float)y / h;
            int r = (int)(0x26 + (0x1C - 0x26) * t), g = (int)(0x26 + (0x1C - 0x26) * t), b = (int)(0x2E + (0x21 - 0x2E) * t);
            for (int x = 0; x < w; x++) bb[y * bb_w + x] = (uint32_t)(r << 16 | g << 8 | b);
        }
        text(L"Bean Dreams", f_big, 0xFFFFFF, 0, h / 2 - S_(46), w, S_(60), DT_CENTER | DT_SINGLELINE);
        const wchar_t *sub = !rt_game_installed() ? L"Recompiled for Windows   \x00b7   install the game to begin"
                             : grabbing ? L"Recompiled for Windows   \x00b7   preparing title art\x2026"
                             : L"Recompiled for Windows";
        text(sub, f_card, C_DIM, 0, h / 2 + S_(14), w, S_(30), DT_CENTER | DT_SINGLELINE);
    }
    /* fade into the window background */
    int fade = S_(56);
    GdiFlush();
    for (int y = h - fade; y < h; y++) {
        float a = (float)(y - (h - fade)) / fade;
        for (int x = 0; x < w; x++) px_blend(&bb[y * bb_w + x], C_BG, a * a);
    }
}

/* ------------------------------------------------------------ pages */

static void read_install_info(char *game, size_t cap) {
    game[0] = 0;
    wchar_t p[MAX_PATH];
    swprintf(p, MAX_PATH, L"%ls\\install.json", game_dir);
    FILE *f = _wfopen(p, L"rb");
    if (!f) return;
    char buf[2048] = {0};
    fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    const char *g = strstr(buf, "\"game\"");
    if (g && (g = strchr(g + 6, '"'))) {
        const char *e = strchr(g + 1, '"');
        if (e && (size_t)(e - g - 1) < cap) { memcpy(game, g + 1, (size_t)(e - g - 1)); game[e - g - 1] = 0; }
    }
}

/* ------------------------------------------------------------ updates */

static RtUpdate upd;                     /* the last check's result */
static volatile LONG checking, updating;
static int update_pct;
static char update_err[256];

static DWORD WINAPI check_thread(LPVOID unused) {
    RtUpdate u;
    rt_update_check(&u);
    upd = u;
    InterlockedExchange(&checking, 0);
    if (wnd) PostMessageW(wnd, WM_APP_UPDATE, 0, 0);
    return 0;
}

static void start_update_check(void) {
    if (updating || InterlockedCompareExchange(&checking, 1, 0)) return;
    CloseHandle(CreateThread(NULL, 0, check_thread, NULL, 0, NULL));
}

static void update_progress(int pct, void *ctx) {
    if (pct != update_pct && wnd) PostMessageW(wnd, WM_APP_UPDATE, 1, (LPARAM)pct);
}

static DWORD WINAPI update_thread(LPVOID unused) {
    update_err[0] = 0;
    int ok = rt_update_download_and_apply(&upd, update_progress, NULL, update_err, sizeof update_err);
    if (wnd) PostMessageW(wnd, WM_APP_UPDATE, 2, ok);
    return 0;
}

static void start_update(void) {
    if (upd.state != RT_UPDATE_AVAILABLE || updating || installing) return;
    wchar_t q[300];
    swprintf(q, 300, L"Download and install Bean Dreams Recomp %hs?\n\nYour installed game, saves and settings are kept. "
                     L"The launcher restarts when it's done.", upd.latest);
    if (MessageBoxW(wnd, q, L"Update", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    stop_title_grab();
    updating = 1;
    update_pct = 0;
    CloseHandle(CreateThread(NULL, 0, update_thread, NULL, 0, NULL));
}

static void update_status(wchar_t *out, int cap) {
    if (updating) swprintf(out, cap, L"Downloading %hs\x2026 %d%%", upd.latest, update_pct);
    else if (checking) swprintf(out, cap, L"Checking for updates\x2026");
    else switch (upd.state) {
    case RT_UPDATE_AVAILABLE: swprintf(out, cap, L"Version %hs is available (you have %hs).", upd.latest, upd.current); break;
    case RT_UPDATE_CURRENT: swprintf(out, cap, L"You have the latest version (%hs).", upd.current); break;
    case RT_UPDATE_NO_RELEASES: swprintf(out, cap, L"No releases have been published yet."); break;
    case RT_UPDATE_ERROR: swprintf(out, cap, L"Couldn't reach GitHub to check for updates."); break;
    default: swprintf(out, cap, L"Updates come from the project's GitHub releases."); break;
    }
}

static void page_play(void) {
    int x = content_x(), w = content_w(), y = S_(BANNER_H + 18);
    int inst = rt_game_installed(), rebuild = inst && rt_game_needs_rebuild();
    Color bg = C_PANEL, edge = C_BORDER, dot = C_DIM;
    const wchar_t *title;
    wchar_t sub[700];
    if (installing) { title = L"Installing\x2026"; swprintf(sub, 700, L"%ls", install_msg); dot = C_ACCENT; }
    else if (last_error[0]) { bg = C_ERR; edge = C_ERR_EDGE; dot = C_ERR_DOT; title = L"Installation failed"; swprintf(sub, 700, L"%ls", last_error); }
    else if (rebuild) { bg = C_WARN; edge = C_WARN_EDGE; dot = C_WARN_DOT; title = L"Update needed";
                        wcscpy(sub, L"This version needs to rebuild the game code from your APK (about half a minute)."); }
    else if (inst) { bg = C_OK; edge = C_OK_EDGE; dot = C_OK_DOT; title = L"Ready to play"; swprintf(sub, 700, L"%ls", game_dir); }
    else { title = L"Not installed"; wcscpy(sub, L"Choose your Bean Dreams APK. The game code is translated and compiled on this PC."); }
    int ch = S_(installing ? 82 : 62);
    card(x, y, w, ch, S_(7), bg, edge);
    circle(x + S_(24), y + S_(22), S_(5.5f), dot);
    text(title, f_card, C_TEXT, x + S_(44), y + S_(9), w - S_(60), S_(24), DT_SINGLELINE | DT_VCENTER);
    text(sub, f_small, 0xD6D6DC, x + S_(44), y + S_(32), w - S_(60), S_(20), DT_SINGLELINE | DT_PATH_ELLIPSIS);
    if (installing) {
        int bx = x + S_(44), bw = w - S_(64), by = y + S_(60);
        rrect(bx, by, bw, S_(8), S_(4), 0x3E3E48, 1);
        rrect(bx, by, bw * install_pct / 100 > S_(8) ? bw * install_pct / 100 : S_(8), S_(8), S_(4), C_ACCENT, 1);
    }
    y += ch + S_(16);

    const wchar_t *bl = rebuild ? L"Rebuild" : inst ? L"Reinstall from APK\x2026" : L"Choose APK\x2026";
    button(H_INSTALL, bl, x, y, S_(230), S_(32), !installing, !inst && !installing);
    text(L"Your own Bean Dreams APK (version 4.8 for Android), or drop it on this window.", f_small, C_DIM,
         x + S_(246), y, w - S_(246), S_(32), DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    y += S_(44);
    button(H_SHORTCUT, L"Create desktop shortcut", x, y, S_(230), S_(32), inst && !installing, 0);
    text(L"Opens this launcher, with the game's own icon.", f_small, C_DIM, x + S_(246), y, w - S_(246), S_(32),
         DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    y += S_(56);

    if (inst) {
        char game[128];
        read_install_info(game, sizeof game);
        wchar_t g[160], line[300];
        MultiByteToWideChar(CP_UTF8, 0, *game ? game : "Bean Dreams", -1, g, 160);
        swprintf(line, 300, L"%ls   \x00b7   translated to x86-64 on this PC", g);
        text(line, f_small, C_FAINT, x, y, w, S_(20), DT_SINGLELINE);
    }
    if (upd.state == RT_UPDATE_AVAILABLE || updating) {   /* update card at the bottom of the page */
        int ch2 = S_(62), cy = bb_h - S_(56) - ch2;
        card(x, cy, w, ch2, S_(7), 0x22303A, 0x3C6E8F);
        circle(x + S_(24), cy + S_(22), S_(5.5f), 0x6FC3F7);
        wchar_t t[160], st[200];
        swprintf(t, 160, L"Update available: %hs", upd.latest);
        update_status(st, 200);
        text(t, f_card, C_TEXT, x + S_(44), cy + S_(9), w - S_(220), S_(24), DT_SINGLELINE | DT_VCENTER);
        text(st, f_small, 0xD6D6DC, x + S_(44), cy + S_(32), w - S_(220), S_(20), DT_SINGLELINE | DT_END_ELLIPSIS);
        if (updating) {
            int bx = x + w - S_(170), bw = S_(150), by = cy + S_(27);
            rrect(bx, by, bw, S_(8), S_(4), 0x3E3E48, 1);
            rrect(bx, by, bw * update_pct / 100 > S_(8) ? bw * update_pct / 100 : S_(8), S_(8), S_(4), 0x6FC3F7, 1);
        } else {
            button(H_UPDATE, L"Update now", x + w - S_(160), cy + S_(15), S_(140), S_(32), !installing, 1);
        }
    }
}

static void page_display(void) {
    heading(L"Display");
    int y = S_(BANNER_H + 60), step = S_(52);
    setting_drop(D_SIZE, L"Window size", L"Size of the game window", y, 1); y += step;
    setting_toggle(T_FULL, L"Fullscreen", L"F11 or Alt+Enter switches while playing", y); y += step;
    setting_toggle(T_EXCL, L"Exclusive fullscreen", L"Switches the display mode, not borderless", y); y += step;
    setting_toggle(T_VSYNC, L"Vertical sync", L"Matches your display's refresh rate", y); y += step + S_(8);
    note(L"The game's logic always runs at 60 updates per second, as on the phone. Wide screens up to 21:9 show more of "
         L"each level; wider ones are pillarboxed.", y);
}

static void page_graphics(void) {
    heading(L"Graphics");
    int y = S_(BANNER_H + 60), step = S_(52);
    setting_drop(D_RENDERER, L"Renderer", L"Automatic tries the driver first, then ANGLE", y, 1); y += step;
    setting_drop(D_MSAA, L"Anti-aliasing", L"Smooths edges (at 100% render scale)", y, opt.render_scale == 100); y += step;
    setting_drop(D_SCALE, L"Render scale", L"Resolution the game renders at", y, 1); y += step;
    setting_drop(D_FILTER, L"Scaling filter", L"Crisp pixels keeps pixel art sharp", y, opt.render_scale != 100); y += step + S_(8);
    note(L"Anti-aliasing applies at 100% render scale; the scaling filter applies at any other scale.", y);
}

static void page_gameplay(void) {
    heading(L"Gameplay");
    int x = content_x(), y = S_(BANNER_H + 60), step = S_(52);
    label_row(L"Volume", L"Music and sound effects", y);
    int sx = x + S_(300), sw = S_(240), sy = y + S_(14);
    rrect(sx, sy - S_(2), sw, S_(6), S_(3), 0x3E3E48, 1);
    rrect(sx, sy - S_(2), sw * opt.volume / 100, S_(6), S_(3), C_ACCENT, 1);
    circle(sx + sw * opt.volume / 100, sy + S_(1), S_(9), hover == H_SLIDER || slider_drag ? 0xFFFFFF : 0xE6E6EA);
    hit(sx - S_(10), sy - S_(12), sw + S_(20), S_(26), H_SLIDER);
    wchar_t v[16];
    swprintf(v, 16, L"%d%%", opt.volume);
    text(v, f_body, C_TEXT, sx + sw + S_(18), y, S_(60), S_(26), DT_SINGLELINE | DT_VCENTER);
    y += step;
    setting_toggle(T_TIMER, L"Speedrun timer", L"Level times in game time; F3 while playing", y); y += step;
    setting_toggle(T_TOASTS, L"Achievement pop-ups", L"Shown in a corner when you earn one", y); y += step;
    setting_toggle(T_CURSOR, L"Hide the mouse cursor", L"While playing; it comes back when moved", y); y += step;
    setting_drop(D_BACKUPS, L"Save backups", L"Copied each time you start the game", y, 1); y += step;
    label_row(L"Discord \"Now playing\"", L"Your Discord application ID (optional)", y);
    int ex = x + S_(300), ew = S_(300), eh = S_(32);
    card(ex, y, ew, eh, S_(5), C_PANEL, GetFocus() == discord_edit ? C_ACCENT : C_BORDER);
    SetWindowPos(discord_edit, NULL, ex + S_(10), y + S_(7), ew - S_(20), eh - S_(13), SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

static const char *pad_display(const char *n) {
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
    heading(L"Controls");
    int x = content_x(), w = content_w(), y = S_(BANNER_H + 56);
    int c0 = S_(250), cw = (w - c0) / 3;
    const wchar_t *cols[] = {L"Key", L"Key 2", L"Controller"};
    text(L"Action", f_key, C_FAINT, x, y, c0, S_(20), DT_SINGLELINE);
    for (int c = 0; c < 3; c++) text(cols[c], f_key, C_FAINT, x + c0 + c * cw + S_(6), y, cw, S_(20), DT_SINGLELINE);
    y += S_(24);
    for (int a = 0; a < ACT_COUNT; a++) {
        int rh = S_(30);
        if (a & 1) rrect(x - S_(8), y, w + S_(8), rh, S_(5), 0x222228, 1);
        wchar_t lw[96];
        MultiByteToWideChar(CP_UTF8, 0, rt_actions[a].label, -1, lw, 96);
        text(lw, f_body, C_TEXT, x, y, c0, rh, DT_SINGLELINE | DT_VCENTER);
        for (int c = 0; c < 3; c++) {
            const char *v = c == 0 ? opt.key1[a] : c == 1 ? opt.key2[a] : opt.pad[a];
            int id = H_CELL + a * 3 + c, cx = x + c0 + c * cw, cy = y + S_(4);
            if (c == 2 && a <= ACT_BACK) {   /* the game's own controller layout: fixed */
                static const wchar_t *fixed[] = {L"D-pad / stick \x2190", L"D-pad / stick \x2192", L"A", L"B"};
                text(fixed[a], f_btn, C_DIM, cx, cy, cw - S_(10), rh - S_(8), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                continue;
            }
            int cap = capturing == a && capture_col == c;
            card(cx, cy, cw - S_(10), rh - S_(8), S_(5), cap ? C_ACCENT_LO : hover == id ? C_PANEL_HI : C_PANEL, cap ? C_ACCENT : C_BORDER);
            wchar_t s[64];
            if (cap) wcscpy(s, c == 2 ? L"Press a button\x2026" : L"Press a key\x2026");
            else MultiByteToWideChar(CP_UTF8, 0, *v ? (c == 2 ? pad_display(v) : v) : "\xe2\x80\x94", -1, s, 64);
            text(s, f_btn, cap ? 0xFFFFFF : *v ? C_TEXT : C_FAINT, cx, cy, cw - S_(10), rh - S_(8), DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            hit(cx, cy, cw - S_(10), rh - S_(8), id);
        }
        y += rh;
    }
    y += S_(10);
    button(H_DEFAULTS, L"Reset to defaults", x, y, S_(160), S_(30), 1, 0);
    text(L"Controller rumble", f_body, C_TEXT, x + S_(250), y, S_(170), S_(30), DT_SINGLELINE | DT_VCENTER);
    toggle(T_RUMBLE, x + S_(410), y + S_(3));
    y += S_(40);
    note(L"Click a box, then press a key or button (right-click clears, Esc cancels). Controllers: d-pad or stick "
         L"to move and pick levels, A select, B back, Start pause; zoomed out, either stick pans the map.", y);
}

static void saves_reload(void) {
    saves_count = rt_saves_list(saves_names, 64);
    if (saves_sel >= saves_count) saves_sel = saves_count - 1;
}

static void page_saves(void) {
    heading(L"Saves");
    int x = content_x(), w = content_w(), y = S_(BANNER_H + 54);
    note(L"A backup of your save is made each time you start the game, if it changed (how many are kept is under Gameplay). "
         L"Restoring one first backs up your current save.", y);
    y += S_(42);
    int rh = S_(30), rows = 7, lh = rows * rh;
    card(x, y, w, lh + S_(2), S_(6), 0x202026, C_BORDER);
    if (!saves_count) text(L"No backups yet.", f_body, C_FAINT, x, y, w, lh, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (saves_scroll > saves_count - rows) saves_scroll = saves_count - rows;
    if (saves_scroll < 0) saves_scroll = 0;
    for (int i = 0; i < rows && saves_scroll + i < saves_count; i++) {
        int k = saves_scroll + i, ry = y + S_(1) + i * rh, id = H_LIST + i;
        if (k == saves_sel) rrect(x + S_(4), ry + S_(2), w - S_(8), rh - S_(4), S_(4), C_ACCENT_LO, 1);
        else if (hover == id) rrect(x + S_(4), ry + S_(2), w - S_(8), rh - S_(4), S_(4), C_PANEL_HI, 1);
        text(saves_names[k], f_body, C_TEXT, x + S_(16), ry, w - S_(32), rh, DT_SINGLELINE | DT_VCENTER);
        if (k == 0) text(L"newest", f_small, k == saves_sel ? 0xDDEEDD : C_FAINT, x, ry, w - S_(16), rh, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
        hit(x, ry, w, rh, id);
    }
    y += lh + S_(14);
    button(H_RESTORE, L"Restore", x, y, S_(130), S_(32), saves_sel >= 0, 0);
    button(H_BACKUP, L"Back up now", x + S_(140), y, S_(130), S_(32), rt_game_installed(), 0);
    button(H_FOLDER, L"Open folder", x + S_(280), y, S_(130), S_(32), 1, 0);
}

/* All of the game's achievements, earned ones (from game\achievements.txt) first, with their dates. */
static void page_achievements(void) {
    int x = content_x(), w = content_w(), y = S_(BANNER_H + 54);
    int total;
    const RtAchievement *all = rt_achievements(&total);
    char earned_date[64][24] = {{0}};
    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%ls\\achievements.txt", game_dir);
    FILE *f = _wfopen(path, L"rb");
    if (f) {
        char ln[256];
        while (fgets(ln, sizeof ln, f)) {
            ln[strcspn(ln, "\r\n")] = 0;
            char *sp = strstr(ln, "  ");
            if (!sp) continue;
            for (int k = 0; k < total && k < 64; k++)
                if (!strcmp(sp + 2, all[k].id) && !earned_date[k][0]) {
                    size_t dl = (size_t)(sp - ln) < sizeof earned_date[k] - 1 ? (size_t)(sp - ln) : sizeof earned_date[k] - 1;
                    memcpy(earned_date[k], ln, dl);
                    earned_date[k][dl] = 0;
                }
        }
        fclose(f);
    }
    int order[64], n = 0, got = 0;
    for (int k = 0; k < total && k < 64; k++) if (earned_date[k][0]) { order[n++] = k; got++; }
    for (int k = 0; k < total && k < 64; k++) if (!earned_date[k][0]) order[n++] = k;

    heading(L"Achievements");
    wchar_t head[64];
    swprintf(head, 64, L"%d of %d earned", got, total);
    text(head, f_body, C_DIM, x, S_(BANNER_H + 14), w, S_(32), DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
    rrect(x, y + S_(4), w, S_(6), S_(3), 0x34343C, 1);
    if (got) rrect(x, y + S_(4), w * got / total < S_(6) ? S_(6) : w * got / total, S_(6), S_(3), C_ACCENT, 1);
    text(L"Earned in this port as the game awards them. Ones earned on your phone stayed with Google Play.",
         f_small, C_DIM, x, y + S_(16), w, S_(20), DT_SINGLELINE | DT_END_ELLIPSIS);
    y += S_(44);
    int rh = S_(48), rows = 6, lh = rows * rh;
    card(x, y, w, lh + S_(2), S_(6), 0x202026, C_BORDER);
    if (ach_scroll > n - rows) ach_scroll = n - rows;
    if (ach_scroll < 0) ach_scroll = 0;
    for (int i = 0; i < rows && ach_scroll + i < n; i++) {
        int k = order[ach_scroll + i], ry = y + S_(1) + i * rh, on = earned_date[k][0] != 0;
        if (i) fill(x + S_(12), ry, w - S_(24), 1, 0x2C2C34);
        if (on) {
            circle(x + S_(26), ry + rh / 2, S_(11), C_ACCENT);
            text(L"\x2713", f_btn, 0xFFFFFF, x + S_(15), ry, S_(22), rh, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else {
            circle(x + S_(26), ry + rh / 2, S_(11), 0x34343C);
            circle(x + S_(26), ry + rh / 2, S_(4), 0x55555F);
        }
        wchar_t name[96], desc[160], dw[32];
        MultiByteToWideChar(CP_UTF8, 0, all[k].title, -1, name, 96);
        MultiByteToWideChar(CP_UTF8, 0, all[k].description, -1, desc, 160);
        text(name, f_card, on ? C_TEXT : C_DIM, x + S_(48), ry + S_(5), w - S_(200), S_(22), DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        text(desc, f_small, on ? C_DIM : C_FAINT, x + S_(48), ry + S_(25), w - S_(64), S_(18), DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        if (on) {
            MultiByteToWideChar(CP_UTF8, 0, earned_date[k], -1, dw, 32);
            text(dw, f_small, C_FAINT, x, ry + S_(5), w - S_(16), S_(22), DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
        }
    }
    /* scroll indicator */
    if (n > rows) {
        int th = lh * rows / n, ty = y + (lh - th) * ach_scroll / (n - rows);
        rrect(x + w - S_(7), ty + S_(4), S_(4), th - S_(8), S_(2), 0x4A4A54, 1);
    }
    hit(x, y, w, lh, H_LIST);   /* for the scroll wheel */
}

static void page_about(void) {
    int x = content_x(), w = content_w(), y = S_(BANNER_H + 16);
    text(L"Bean Dreams Recomp", f_head, C_TEXT, x, y, w, S_(32), DT_SINGLELINE | DT_VCENTER);
    text(L"Version " BDR_VER_STRING, f_body, C_DIM, x, y, w, S_(32), DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
    y += S_(42);
    const wchar_t *about =
        L"An unofficial Windows port of Bean Dreams for Android, made by static recompilation: the game's ARM64 code "
        L"from your own APK is translated to C and compiled for x86-64 on this PC the first time you install it. "
        L"No game code, levels, art or sound is included with this program (only the game's icon).";
    int hgt = text_height(about, f_body, w);
    text(about, f_body, C_TEXT, x, y, w, hgt, DT_WORDBREAK);
    y += hgt + S_(18);
    button(H_OPEN_GAME, L"Game folder", x, y, S_(150), S_(32), 1, 0);
    button(H_OPEN_SHOTS, L"Screenshots", x + S_(160), y, S_(150), S_(32), 1, 0);
    button(H_OPEN_LOG, L"Log file", x + S_(320), y, S_(150), S_(32), 1, 0);
    button(H_OPEN_LICENSES, L"Licenses", x + S_(480), y, S_(150), S_(32), 1, 0);
    y += S_(46);
    button(H_RETITLE, grabbing ? L"Refreshing banner\x2026" : L"Refresh banner art", x, y, S_(230), S_(32),
           rt_game_installed() && !rt_game_needs_rebuild() && !grabbing, 0);
    text(L"Takes the banner from the game's title screen again.", f_small, C_DIM, x + S_(246), y, w - S_(246), S_(32),
         DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    y += S_(46);
    {
        wchar_t st[200];
        update_status(st, 200);
        if (upd.state == RT_UPDATE_AVAILABLE || updating)
            button(H_UPDATE, updating ? L"Updating\x2026" : L"Update now", x, y, S_(230), S_(32), !updating && !installing, 1);
        else
            button(H_CHECK_UPDATE, checking ? L"Checking\x2026" : L"Check for updates", x, y, S_(230), S_(32), !checking, 0);
        text(st, f_small, C_DIM, x + S_(246), y, w - S_(246), S_(32), DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    }
    y += S_(52);
    note(L"Bean Dreams is \x00a9 Kumobius. This project is not affiliated with or endorsed by Kumobius. "
         L"Built with SDL3, LLVM/Clang (llvm-mingw), Python and ANGLE.", y);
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
    int ready = rt_game_installed() && !rt_game_needs_rebuild() && !installing;
    int py = bb_h - S_(124), px = S_(20), pw = w - S_(40), ph = S_(58);
    Color pc = !ready ? 0x34343C : pressed == H_PLAY ? C_ACCENT_LO : hover == H_PLAY ? C_ACCENT_HI : C_ACCENT;
    if (ready) rrect(px, py + S_(3), pw, ph, S_(8), 0x000000, 0.35f);   /* shadow */
    rrect(px, py, pw, ph, S_(8), pc, 1);
    if (ready) rrect(px + S_(2), py + S_(2), pw - S_(4), ph / 2 - S_(2), S_(6), 0xFFFFFF, 0.08f);   /* sheen */
    text(L"PLAY", f_play, ready ? 0xFFFFFF : C_FAINT, px, py, pw, ph, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (ready) hit(px, py, pw, ph, H_PLAY);
    int by = py + ph + S_(12), bw = (pw - S_(10)) / 2;
    int d = dirty();
    card(px, by, bw, S_(30), S_(5), hover == H_SAVE && d ? C_PANEL_HI : C_PANEL, d ? C_ACCENT : C_BORDER);
    text(L"Save", f_btn, d ? C_TEXT : C_FAINT, px, by, bw, S_(30), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (d) hit(px, by, bw, S_(30), H_SAVE);
    button(H_QUIT, L"Quit", px + bw + S_(10), by, bw, S_(30), 1, 0);
}

static void draw_footer(void) {
    int x = content_x(), y = bb_h - S_(40), h = S_(24);
    if (flash[0] && GetTickCount64() < flash_until) {
        wchar_t w[128];
        MultiByteToWideChar(CP_UTF8, 0, flash, -1, w, 128);
        int tw = text_width(w, f_btn) + S_(28);
        rrect(x, y - S_(2), tw, h + S_(4), S_(6), C_OK, 1);
        text(w, f_btn, C_TEXT, x, y - S_(2), tw, h + S_(4), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return;
    }
    const wchar_t *keys[][2] = {{L"Enter", L"Play"}, {L"Esc", L"Quit"}, {L"Ctrl+S", L"Save"}};
    for (int i = 0; i < 3; i++) {
        int kw = text_width(keys[i][0], f_key) + S_(14);
        rrect(x, y, kw, h, S_(4), 0x2C2C34, 1);
        text(keys[i][0], f_key, C_TEXT, x, y, kw, h, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        x += kw + S_(7);
        text(keys[i][1], f_small, C_DIM, x, y, S_(80), h, DT_SINGLELINE | DT_VCENTER);
        x += text_width(keys[i][1], f_small) + S_(22);
    }
    text(dirty() ? L"Unsaved changes are saved when you press Play." : L"Settings are saved when you press Play.",
         f_small, dirty() ? C_DIM : C_FAINT, x, y, bb_w - x - S_(24), h, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
}

static void paint(HDC dc) {
    RECT cr;
    GetClientRect(wnd, &cr);
    bb_resize(cr.right, cr.bottom);
    n_hits = 0;
    fill(0, 0, bb_w, bb_h, C_BG);
    draw_banner();
    draw_sidebar();
    if (page != P_GAMEPLAY) ShowWindow(discord_edit, SW_HIDE);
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
    GdiFlush();
    BitBlt(dc, 0, 0, bb_w, bb_h, bb_dc, 0, 0, SRCCOPY);
}

/* ------------------------------------------------------------ actions */

static void open_folder(const wchar_t *path) {
    CreateDirectoryW(path, NULL);
    ShellExecuteW(NULL, L"open", path, NULL, NULL, SW_SHOWNORMAL);
}

static void start_install(const wchar_t *apk) {
    stop_title_grab();
    installing = 1;
    last_error[0] = 0;
    install_pct = 0;
    wcscpy(install_msg, L"Starting\x2026");
    page = P_PLAY;
    redraw();
    CloseHandle(CreateThread(NULL, 0, install_thread, _wcsdup(apk), 0, NULL));
}

static void choose_apk(void) {
    if (rt_game_installed() && rt_game_needs_rebuild()) {
        wchar_t apk[MAX_PATH];
        swprintf(apk, MAX_PATH, L"%ls\\bean-dreams.apk", game_dir);
        if (exists(apk)) { start_install(apk); return; }
    }
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW of = {sizeof of};
    of.hwndOwner = wnd;
    of.lpstrFilter = L"Android package (*.apk)\0*.apk\0All files\0*.*\0";
    of.lpstrFile = file;
    of.nMaxFile = MAX_PATH;
    of.lpstrTitle = L"Choose your Bean Dreams APK";
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&of)) start_install(file);
}

static void open_dropdown(int d) {
    RECT r = hit_rect(H_DROP + d);
    POINT p = {r.left, r.bottom + S_(2)};
    ClientToScreen(wnd, &p);
    HMENU m = CreatePopupMenu();
    int cur = drop_get(d);
    for (int i = 0; i < drop_count(d); i++) {
        wchar_t s[64];
        drop_label(d, i, s);
        AppendMenuW(m, MF_STRING | (i == cur ? MF_CHECKED : 0), (UINT_PTR)(i + 1), s);
    }
    int sel = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_NONOTIFY, p.x, p.y, wnd, NULL);
    DestroyMenu(m);
    if (sel > 0) drop_set(d, sel - 1);
    redraw();
}

static void set_volume_from_x(int mx) {
    RECT r = hit_rect(H_SLIDER);
    int sx = r.left + S_(10), sw = (r.right - r.left) - S_(20);
    int v = (int)lroundf((mx - sx) * 100.0f / (sw ? sw : 1));
    opt.volume = v < 0 ? 0 : v > 100 ? 100 : v;
    redraw();
}

static void start_capture(int a, int col) {
    capturing = a;
    capture_col = col;
    if (col == 2) {
        if (!sdl_pad_ready) sdl_pad_ready = SDL_Init(SDL_INIT_GAMEPAD);
        SetTimer(wnd, 1, 30, NULL);
    }
    SetFocus(wnd);
    redraw();
}

static void end_capture(void) {
    capturing = -1;
    KillTimer(wnd, 1);
    redraw();
}

static const char *vk_to_sdl_name(UINT vk, LPARAM lp) {
    SDL_Keycode k = SDLK_UNKNOWN;
    int ext = (lp >> 24) & 1;
    if (vk >= 'A' && vk <= 'Z') k = (SDL_Keycode)('a' + (vk - 'A'));
    else if (vk >= '0' && vk <= '9') k = (SDL_Keycode)vk;
    else if (vk >= VK_F1 && vk <= VK_F24) k = SDLK_F1 + (vk - VK_F1) <= SDLK_F12 ? SDLK_F1 + (SDL_Keycode)(vk - VK_F1)
                                                                               : SDLK_F13 + (SDL_Keycode)(vk - VK_F13);
    else if (vk >= VK_NUMPAD1 && vk <= VK_NUMPAD9) k = SDLK_KP_1 + (SDL_Keycode)(vk - VK_NUMPAD1);
    else switch (vk) {
        case VK_NUMPAD0: k = SDLK_KP_0; break;
        case VK_SPACE: k = SDLK_SPACE; break;
        case VK_RETURN: k = ext ? SDLK_KP_ENTER : SDLK_RETURN; break;
        case VK_ESCAPE: k = SDLK_ESCAPE; break;
        case VK_BACK: k = SDLK_BACKSPACE; break;
        case VK_TAB: k = SDLK_TAB; break;
        case VK_LEFT: k = SDLK_LEFT; break;
        case VK_RIGHT: k = SDLK_RIGHT; break;
        case VK_UP: k = SDLK_UP; break;
        case VK_DOWN: k = SDLK_DOWN; break;
        case VK_SHIFT: k = (MapVirtualKeyW((lp >> 16) & 0xFF, MAPVK_VSC_TO_VK_EX) == VK_RSHIFT) ? SDLK_RSHIFT : SDLK_LSHIFT; break;
        case VK_CONTROL: k = ext ? SDLK_RCTRL : SDLK_LCTRL; break;
        case VK_MENU: k = ext ? SDLK_RALT : SDLK_LALT; break;
        case VK_INSERT: k = SDLK_INSERT; break;
        case VK_DELETE: k = SDLK_DELETE; break;
        case VK_HOME: k = SDLK_HOME; break;
        case VK_END: k = SDLK_END; break;
        case VK_PRIOR: k = SDLK_PAGEUP; break;
        case VK_NEXT: k = SDLK_PAGEDOWN; break;
        default: {
            UINT ch = MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR) & 0xFFFF;
            if (ch >= 32 && ch < 127) k = (SDL_Keycode)(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
        }
    }
    return k == SDLK_UNKNOWN ? NULL : SDL_GetKeyName(k);
}

static char *cell_value(int a, int col) { return col == 0 ? opt.key1[a] : col == 1 ? opt.key2[a] : opt.pad[a]; }

static int confirm_quit(void) {
    if (updating) { MessageBoxW(wnd, L"An update is being installed. Please wait until it finishes.", L"Bean Dreams Recomp", MB_ICONINFORMATION); return 0; }
    if (installing && MessageBoxW(wnd, L"The game is still being installed. Quit anyway?", L"Bean Dreams Recomp",
                                  MB_YESNO | MB_ICONQUESTION) != IDYES)
        return 0;
    if (dirty()) {
        int r = MessageBoxW(wnd, L"Save your changes to the settings?", L"Bean Dreams Recomp", MB_YESNOCANCEL | MB_ICONQUESTION);
        if (r == IDCANCEL) return 0;
        if (r == IDYES) save_settings();
    }
    return 1;
}

static void play(void) {
    if (!rt_game_installed() || rt_game_needs_rebuild() || installing || updating) return;
    save_settings();
    stop_title_grab();
    play_requested = 1;
    DestroyWindow(wnd);
}

static void click(int id, int mx) {
    if (id >= H_NAV && id < H_NAV + P_COUNT) { page = id - H_NAV; end_capture(); if (page == P_SAVES) saves_reload(); }
    else if (id == H_PLAY) play();
    else if (id == H_SAVE) { save_settings(); say("Settings saved"); }
    else if (id == H_QUIT) { if (confirm_quit()) DestroyWindow(wnd); }
    else if (id == H_INSTALL) choose_apk();
    else if (id == H_SHORTCUT) say(rt_make_shortcut(NULL) ? "Shortcut created on your desktop" : "The shortcut could not be created");
    else if (id >= H_DROP && id < H_DROP + D_COUNT) open_dropdown(id - H_DROP);
    else if (id >= H_TOGGLE && id < H_TOGGLE + T_COUNT) { int *p = toggle_ptr(id - H_TOGGLE); *p = !*p; }
    else if (id == H_SLIDER) { slider_drag = 1; SetCapture(wnd); set_volume_from_x(mx); }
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
        wchar_t q[256];
        swprintf(q, 256, L"Restore the backup from %ls?\n\nYour current save is backed up first.", saves_names[saves_sel]);
        if (MessageBoxW(wnd, q, L"Saves", MB_YESNO | MB_ICONQUESTION) == IDYES) {
            say(rt_saves_restore(saves_names[saves_sel]) ? "Backup restored" : "The backup could not be restored");
            saves_reload();
            saves_sel = -1;
        }
    }
    else if (id == H_BACKUP) { rt_saves_backup(0); saves_reload(); say("Backed up"); }
    else if (id == H_FOLDER) { wchar_t p[MAX_PATH]; swprintf(p, MAX_PATH, L"%ls\\save-backups", game_dir); open_folder(p); }
    else if (id == H_OPEN_GAME) open_folder(game_dir);
    else if (id == H_OPEN_SHOTS) { wchar_t p[MAX_PATH]; swprintf(p, MAX_PATH, L"%ls\\screenshots", exe_dir); open_folder(p); }
    else if (id == H_OPEN_LOG) {
        wchar_t p[MAX_PATH];
        swprintf(p, MAX_PATH, L"%ls\\bdr_runtime.log", game_dir);
        if (exists(p)) ShellExecuteW(NULL, L"open", p, NULL, NULL, SW_SHOWNORMAL); else say("No log yet: it is written when you play");
    }
    else if (id == H_OPEN_LICENSES) { wchar_t p[MAX_PATH]; swprintf(p, MAX_PATH, L"%ls\\licenses", exe_dir); if (exists(p)) open_folder(p); else say("No licenses folder in this build"); }
    else if (id == H_RETITLE) start_title_grab();
    else if (id == H_UPDATE) start_update();
    else if (id == H_CHECK_UPDATE) start_update_check();
    redraw();
}

/* ------------------------------------------------------------ window */

static void apply_dark_chrome(HWND h) {
    /* dark title bar (Windows 10 1809+/11) and dark popup menus; both are optional niceties */
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (dwm) {
        typedef HRESULT (WINAPI *SetAttr)(HWND, DWORD, LPCVOID, DWORD);
        SetAttr set = (SetAttr)(void *)GetProcAddress(dwm, "DwmSetWindowAttribute");
        BOOL on = TRUE;
        if (set && FAILED(set(h, 20, &on, sizeof on))) set(h, 19, &on, sizeof on);
        COLORREF cap = RGB(0x1C, 0x1C, 0x21);
        if (set) set(h, 35, &cap, sizeof cap);   /* caption colour (Windows 11) */
    }
    HMODULE ux = LoadLibraryW(L"uxtheme.dll");
    if (ux) {
        typedef int (WINAPI *SetMode)(int);
        typedef void (WINAPI *Flush)(void);
        SetMode mode = (SetMode)(void *)GetProcAddress(ux, MAKEINTRESOURCEA(135));   /* SetPreferredAppMode */
        Flush flush = (Flush)(void *)GetProcAddress(ux, MAKEINTRESOURCEA(136));      /* FlushMenuThemes */
        if (mode) mode(2);   /* force dark */
        if (flush) flush();
    }
}

static void on_dpi(void) {
    K = GetDpiForWindow(wnd) / 96.0f;
    make_fonts();
    if (discord_edit) SendMessageW(discord_edit, WM_SETFONT, (WPARAM)f_body, TRUE);
    if (banner) { rt_image_free(banner); banner = NULL; }
}

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        paint(dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEMOVE: {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        if (slider_drag) { set_volume_from_x(x); return 0; }
        int id = hit_at(x, y);
        if (id != hover) { hover = id; redraw(); }
        TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
        return 0;
    }
    case WM_MOUSELEAVE: if (hover && !slider_drag) { hover = 0; redraw(); } return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) { SetCursor(LoadCursorW(NULL, hover ? IDC_HAND : IDC_ARROW)); return TRUE; }
        break;
    case WM_LBUTTONDOWN: {
        SetFocus(h);
        int id = hit_at(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        if (capturing >= 0 && !(id >= H_CELL && id < H_CELL + ACT_COUNT * 3)) end_capture();
        if (id == H_SLIDER) { click(id, GET_X_LPARAM(lp)); return 0; }
        pressed = id;
        if (id) SetCapture(h);
        redraw();
        return 0;
    }
    case WM_LBUTTONUP: {
        if (slider_drag) { slider_drag = 0; ReleaseCapture(); redraw(); return 0; }
        int id = hit_at(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        int was = pressed;
        pressed = 0;
        ReleaseCapture();
        if (id && id == was) click(id, GET_X_LPARAM(lp));
        else redraw();
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        int id = hit_at(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        if (id >= H_LIST && id < H_LIST + 16 && page == P_SAVES) { click(id, 0); click(H_RESTORE, 0); }
        return 0;
    }
    case WM_RBUTTONUP: {
        int id = hit_at(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        if (id >= H_CELL && id < H_CELL + ACT_COUNT * 3) { cell_value((id - H_CELL) / 3, (id - H_CELL) % 3)[0] = 0; end_capture(); }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        int d = GET_WHEEL_DELTA_WPARAM(wp) > 0 ? -1 : 1;
        if (page == P_SAVES) saves_scroll += d;
        else if (page == P_ACHIEVEMENTS) ach_scroll += d;
        redraw();
        return 0;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (capturing >= 0) {
            if (wp == VK_ESCAPE && !(GetKeyState(VK_SHIFT) & 0x8000)) { end_capture(); return 0; }
            if (capture_col == 2) return 0;   /* waiting for a controller button */
            const char *name = vk_to_sdl_name((UINT)wp, lp);
            if (name && *name) { snprintf(cell_value(capturing, capture_col), 32, "%s", name); end_capture(); }
            return 0;
        }
        if (msg == WM_SYSKEYDOWN) break;
        if (wp == VK_RETURN) play();
        else if (wp == VK_ESCAPE) { if (confirm_quit()) DestroyWindow(h); }
        else if (wp == 'S' && (GetKeyState(VK_CONTROL) & 0x8000)) { save_settings(); say("Settings saved"); }
        else if (wp == VK_DOWN || wp == VK_UP) { page = (page + (wp == VK_DOWN ? 1 : P_COUNT - 1)) % P_COUNT; if (page == P_SAVES) saves_reload(); redraw(); }
        return 0;
    case WM_TIMER:
        if (wp == 1 && capturing >= 0 && capture_col == 2) {
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_EVENT_GAMEPAD_ADDED) SDL_OpenGamepad(ev.gdevice.which);
                else if (ev.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
                    const char *n = SDL_GetGamepadStringForButton((SDL_GamepadButton)ev.gbutton.button);
                    if (n) { snprintf(opt.pad[capturing], 32, "%s", n); end_capture(); break; }
                }
            }
        } else if (wp == 2) { KillTimer(h, 2); redraw(); }
        return 0;
    case WM_COMMAND:
        if ((HWND)lp == discord_edit && HIWORD(wp) == EN_CHANGE) {
            wchar_t w[64];
            GetWindowTextW(discord_edit, w, 64);
            WideCharToMultiByte(CP_UTF8, 0, w, -1, opt.discord_id, sizeof opt.discord_id, NULL, NULL);
            redraw();
        } else if ((HWND)lp == discord_edit && (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS)) {
            redraw();
        }
        return 0;
    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, RGB(0xED, 0xED, 0xF0));
        SetBkColor(dc, RGB(0x26, 0x26, 0x2D));
        return (LRESULT)edit_brush;
    }
    case WM_DROPFILES: {
        wchar_t f[MAX_PATH];
        if (DragQueryFileW((HDROP)wp, 0, f, MAX_PATH) && !installing) start_install(f);
        DragFinish((HDROP)wp);
        return 0;
    }
    case WM_APP_PROGRESS: {
        wchar_t *m = (wchar_t *)lp;
        install_pct = (int)wp;
        wcsncpy(install_msg, m, 511);
        free(m);
        redraw();
        return 0;
    }
    case WM_APP_FINISHED:
        installing = 0;
        /* remember the last install error until an install succeeds */
        WritePrivateProfileStringW(L"launcher", L"last_error", wp ? last_error : NULL, settings_path);
        if (!wp) {
            wchar_t p[MAX_PATH];
            swprintf(p, MAX_PATH, L"%ls\\icon.png", game_dir); DeleteFileW(p);    /* a new APK: new icon, new art */
            swprintf(p, MAX_PATH, L"%ls\\icon.ico", game_dir); DeleteFileW(p);
            rt_game_icon_extract();
            load_icon();
            start_title_grab();
        }
        redraw();
        if (wp) MessageBoxW(h, last_error, L"Installation failed", MB_ICONERROR);
        return 0;
    case WM_APP_UPDATE:
        if (wp == 1) update_pct = (int)lp;
        else if (wp == 2) {
            updating = 0;
            if (lp) {   /* restart into the new version */
                wchar_t exe[MAX_PATH];
                GetModuleFileNameW(NULL, exe, MAX_PATH);
                STARTUPINFOW si = {sizeof si};
                PROCESS_INFORMATION pi;
                if (CreateProcessW(exe, NULL, NULL, NULL, FALSE, 0, NULL, exe_dir, &si, &pi)) {
                    CloseHandle(pi.hThread);
                    CloseHandle(pi.hProcess);
                }
                DestroyWindow(h);
                return 0;
            }
            wchar_t m[300];
            MultiByteToWideChar(CP_UTF8, 0, update_err[0] ? update_err : "The update failed.", -1, m, 300);
            MessageBoxW(h, m, L"Update failed", MB_ICONERROR);
        }
        redraw();
        return 0;
    case WM_APP_TITLE:
        load_title_art();
        redraw();
        return 0;
    case WM_DPICHANGED: {
        RECT *r = (RECT *)lp;
        on_dpi();
        SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        redraw();
        return 0;
    }
    case WM_CLOSE:
        if (confirm_quit()) DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        stop_title_grab();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* Returns 1 if the player pressed Play. */
int rt_launcher_run(void) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    opt = opt_saved = rt_settings_load();

    WNDCLASSW wc = {0};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(0x1C, 0x1C, 0x21));
    wc.lpszClassName = L"BeanDreamsRecompLauncher";
    wc.hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1));
    if (!wc.hIcon) wc.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    RegisterClassW(&wc);
    edit_brush = CreateSolidBrush(RGB(0x26, 0x26, 0x2D));

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    wnd = CreateWindowW(wc.lpszClassName, L"Bean Dreams", style, CW_USEDEFAULT, CW_USEDEFAULT, 100, 100, NULL, NULL,
                        wc.hInstance, NULL);
    apply_dark_chrome(wnd);
    on_dpi();
    UINT dpi = GetDpiForWindow(wnd);
    RECT r = {0, 0, S_(WIN_W), S_(WIN_H)};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, dpi);
    /* centre on the monitor the window opened on */
    MONITORINFO mi = {sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST), &mi);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    SetWindowPos(wnd, NULL, mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - ww) / 2,
                 mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - wh) / 2, ww, wh, SWP_NOZORDER);
    DragAcceptFiles(wnd, TRUE);

    discord_edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, wnd, NULL, wc.hInstance, NULL);
    SendMessageW(discord_edit, WM_SETFONT, (WPARAM)f_body, TRUE);
    SendMessageW(discord_edit, EM_SETCUEBANNER, TRUE, (LPARAM)L"Not set");
    {
        wchar_t did[64];
        MultiByteToWideChar(CP_UTF8, 0, opt.discord_id, -1, did, 64);
        SetWindowTextW(discord_edit, did);
    }

    if (!rt_game_installed()) {
        wchar_t prev[512];
        GetPrivateProfileStringW(L"launcher", L"last_error", L"", prev, 512, settings_path);
        if (prev[0]) swprintf(last_error, 512, L"The last install failed: %ls", prev);
    } else if (rt_game_needs_rebuild()) {
        page = P_PLAY;
    }
    load_icon();
    load_title_art();
    if (!title_src) start_title_grab();
    rt_update_cleanup();
    start_update_check();
    saves_reload();

    ShowWindow(wnd, SW_SHOW);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return play_requested;
}
