/* Portable layer on SDL3 (see os.h). */
#include "os.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

static char exe_dir[OS_PATH], data_dir[OS_PATH], game_dir[OS_PATH];

static void strip_sep(char *p) {
    size_t n = strlen(p);
    while (n > 1 && (p[n - 1] == '/' || p[n - 1] == '\\')) p[--n] = 0;
}

void os_paths_init(void) {
    const char *base = SDL_GetBasePath();   /* ends with a separator */
    snprintf(exe_dir, sizeof exe_dir, "%s", base ? base : ".");
    strip_sep(exe_dir);
    snprintf(data_dir, sizeof data_dir, "%s", exe_dir);
#ifdef __APPLE__
    /* an .app is read-only (and may run from a randomised copy when downloaded), so the player's files
     * live in ~/Library/Application Support/BeanDreamsRecomp */
    char *pref = SDL_GetPrefPath(NULL, "BeanDreamsRecomp");
    if (pref) { snprintf(data_dir, sizeof data_dir, "%s", pref); SDL_free(pref); strip_sep(data_dir); }
#endif
    os_join(game_dir, sizeof game_dir, data_dir, "game", NULL);
}

const char *os_exe_dir(void) { return exe_dir; }
const char *os_data_dir(void) { return data_dir; }
const char *os_game_dir(void) { return game_dir; }

const char *os_exe_path(void) {
    static char path[OS_PATH];
    if (path[0]) return path;
#ifdef _WIN32
    wchar_t w[OS_PATH];
    DWORD n = GetModuleFileNameW(NULL, w, OS_PATH);
    if (n && n < OS_PATH) WideCharToMultiByte(CP_UTF8, 0, w, -1, path, sizeof path, NULL, NULL);
#elif defined(__APPLE__)
    uint32_t sz = sizeof path;
    if (_NSGetExecutablePath(path, &sz)) path[0] = 0;
#else
    ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);
    path[n > 0 ? n : 0] = 0;
#endif
    if (!path[0]) os_join(path, sizeof path, exe_dir, "BeanDreamsRecomp", NULL);
    return path;
}

void os_window_dark_titlebar(struct SDL_Window *w) {
#ifdef _WIN32
    HWND hwnd = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(w), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
    if (!hwnd) return;
    BOOL dark = TRUE;
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (!dwm) return;
    typedef HRESULT(WINAPI * SetAttr)(HWND, DWORD, LPCVOID, DWORD);
    SetAttr set = (SetAttr)(void *)GetProcAddress(dwm, "DwmSetWindowAttribute");
    if (!set) return;
    if (set(hwnd, 20, &dark, sizeof dark) != S_OK) set(hwnd, 19, &dark, sizeof dark);   /* DWMWA_USE_IMMERSIVE_DARK_MODE */
    COLORREF black = RGB(0, 0, 0);
    set(hwnd, 34, &black, sizeof black);   /* DWMWA_BORDER_COLOR (Windows 11; ignored on 10) */
#else
    (void)w;
#endif
}

char *os_join(char *out, size_t cap, const char *a, ...) {
    va_list ap;
    va_start(ap, a);
    snprintf(out, cap, "%s", a);
    for (const char *p; (p = va_arg(ap, const char *));) {
        size_t n = strlen(out);
        if (n && out[n - 1] != '/' && out[n - 1] != '\\') snprintf(out + n, cap - n, "%s%s", OS_SEP, p);
        else snprintf(out + n, cap - n, "%s", p);
    }
    va_end(ap);
    return out;
}

FILE *os_fopen(const char *path, const char *mode) {
#ifdef _WIN32
    wchar_t wp[OS_PATH], wm[16];
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, OS_PATH);
    MultiByteToWideChar(CP_UTF8, 0, mode, -1, wm, 16);
    return _wfopen(wp, wm);
#else
    return fopen(path, mode);
#endif
}

int os_exists(const char *path) { return SDL_GetPathInfo(path, NULL); }

int os_is_dir(const char *path) {
    SDL_PathInfo info;
    return SDL_GetPathInfo(path, &info) && info.type == SDL_PATHTYPE_DIRECTORY;
}

int os_mkdir(const char *path) { return SDL_CreateDirectory(path); }
int os_remove(const char *path) { return SDL_RemovePath(path); }
int os_copy_file(const char *from, const char *to) {
    if (!SDL_CopyFile(from, to)) return 0;
#ifndef _WIN32
    struct stat st;   /* keep the executable bit (the launcher, bundled tools) */
    if (!stat(from, &st)) chmod(to, st.st_mode & 07777);
#endif
    return 1;
}

int os_rename(const char *from, const char *to) {
    if (SDL_RenamePath(from, to)) return 1;
    SDL_RemovePath(to);                       /* some systems won't rename over an existing file */
    return SDL_RenamePath(from, to);
}

int64_t os_file_size(const char *path) {
    SDL_PathInfo info;
    return SDL_GetPathInfo(path, &info) ? (int64_t)info.size : -1;
}

int64_t os_file_mtime(const char *path) {
    SDL_PathInfo info;
    return SDL_GetPathInfo(path, &info) ? (int64_t)info.modify_time : 0;
}

char *os_read_file(const char *path, size_t *len) {
    FILE *f = os_fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)(n > 0 ? n : 0) + 1);
    size_t got = fread(buf, 1, (size_t)(n > 0 ? n : 0), f);
    fclose(f);
    buf[got] = 0;
    if (len) *len = got;
    return buf;
}

int os_write_file(const char *path, const void *data, size_t len) {
    FILE *f = os_fopen(path, "wb");
    if (!f) return 0;
    int ok = fwrite(data, 1, len, f) == len;
    return fclose(f) == 0 && ok;
}

typedef struct { os_dir_fn fn; void *ctx; const char *dir; } ListCtx;

static SDL_EnumerationResult list_cb(void *userdata, const char *dirname, const char *fname) {
    ListCtx *c = userdata;
    char full[OS_PATH];
    os_join(full, sizeof full, c->dir, fname, NULL);
    return c->fn(c->ctx, fname, os_is_dir(full)) ? SDL_ENUM_SUCCESS : SDL_ENUM_CONTINUE;
}

int os_list_dir(const char *dir, os_dir_fn fn, void *ctx) {
    ListCtx c = {fn, ctx, dir};
    return SDL_EnumerateDirectory(dir, list_cb, &c);
}

static int remove_cb(void *ctx, const char *name, int is_dir) {
    char p[OS_PATH];
    os_join(p, sizeof p, (const char *)ctx, name, NULL);
    if (is_dir) os_remove_tree(p);
    else SDL_RemovePath(p);
    return 0;
}

void os_remove_tree(const char *path) {
    if (!os_exists(path)) return;
    if (os_is_dir(path)) os_list_dir(path, remove_cb, (void *)path);
    SDL_RemovePath(path);
}

/* ------------------------------------------------------------ processes */

int os_run(const char *const *argv, const char *cwd, void (*line)(void *ctx, const char *text), void *ctx,
           volatile long *cancel) {
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void *)argv);
    if (cwd) SDL_SetStringProperty(props, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING, cwd);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
#ifdef _WIN32
    /* no console window. Elsewhere a background child is never reaped: SDL then polls kill(pid, 0), which
     * keeps succeeding on the zombie, so waiting would never end (and the exit code would always be 0). */
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
#endif
    SDL_Process *p = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    if (!p) return -1;
    SDL_IOStream *out = SDL_GetProcessOutput(p);
    char buf[4096], ln[4096];
    size_t ll = 0;
    int code = -1, exited = 0;
    for (;;) {
        if (cancel && *cancel) { SDL_KillProcess(p, true); break; }
        size_t n = out ? SDL_ReadIO(out, buf, sizeof buf) : 0;
        if (n == 0) {
            if (!out || SDL_GetIOStatus(out) == SDL_IO_STATUS_EOF || SDL_GetIOStatus(out) == SDL_IO_STATUS_ERROR) break;
            /* the pipe does not always report EOF (macOS): stop once the program has exited and its output is read */
            if (exited) break;
            if (SDL_WaitProcess(p, false, &code)) { exited = 1; continue; }
            SDL_Delay(5);
            continue;
        }
        for (size_t i = 0; i < n; i++) {
            if (buf[i] == '\r') continue;
            if (buf[i] != '\n' && ll < sizeof ln - 1) { ln[ll++] = buf[i]; continue; }
            ln[ll] = 0;
            ll = 0;
            if (line) line(ctx, ln);
        }
    }
    if (ll && line) { ln[ll] = 0; line(ctx, ln); }
    SDL_WaitProcess(p, true, &code);
    SDL_DestroyProcess(p);
    return code;
}

int os_spawn(const char *const *argv, const char *cwd) {
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void *)argv);
    if (cwd) SDL_SetStringProperty(props, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING, cwd);
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    SDL_Process *p = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    if (!p) return 0;
    SDL_DestroyProcess(p);   /* keeps running */
    return 1;
}

/* ------------------------------------------------------------ desktop */

static void open_path(const char *path) {
    char url[OS_PATH + 16] = "file:///";
    size_t n = strlen(url);
    for (const char *s = path; *s && n < sizeof url - 4; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '\\') url[n++] = '/';
        else if (c == ' ' || c == '#' || c == '%') n += (size_t)snprintf(url + n, sizeof url - n, "%%%02X", c);
        else url[n++] = (char)c;
    }
    url[n] = 0;
    if (path[0] == '/') memmove(url + 7, url + 8, strlen(url + 8) + 1);   /* file:///abs on POSIX */
    SDL_OpenURL(url);
}

void os_open_folder(const char *path) { os_mkdir(path); open_path(path); }
void os_open_file(const char *path) { open_path(path); }

void os_local_time(int *y, int *mo, int *d, int *h, int *mi, int *s, int *ms) {
    SDL_Time now;
    SDL_DateTime dt;
    SDL_GetCurrentTime(&now);
    SDL_TimeToDateTime(now, &dt, true);
    if (y) *y = dt.year;
    if (mo) *mo = dt.month;
    if (d) *d = dt.day;
    if (h) *h = dt.hour;
    if (mi) *mi = dt.minute;
    if (s) *s = dt.second;
    if (ms) *ms = dt.nanosecond / 1000000;
}

void *os_alloc_pages(size_t size) {
#ifdef _WIN32
    return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
#endif
}
