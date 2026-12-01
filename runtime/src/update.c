/* Updates from the project's GitHub releases.
 *
 * Check: GET https://api.github.com/repos/<repo>/releases/latest and compare its tag with this build's
 * version. Update: download the release's .zip asset, unpack it with Windows' tar.exe, and copy the
 * program's files over this install. game\ (the player's game, saves, backups), bdr_settings.ini,
 * screenshots\ and logs are never touched. Files in use (this exe, SDL3.dll) can't be overwritten,
 * so they are renamed to *.old first and removed on the next start. */
#define UNICODE
#define _UNICODE
#include "rt.h"
#include "version.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <winhttp.h>

#define UPDATE_REPO L"Tacitts/BeanDreamsRecomp"

static void set_err(char *err, size_t cap, const char *msg) { if (err) snprintf(err, cap, "%s", msg); }

/* GET an https URL into memory (or a file when `file` is set). Follows redirects (release assets
 * redirect to GitHub's download host). Returns the HTTP status, 0 on a network error. */
static int http_get(const wchar_t *url, char **body, size_t *len, const wchar_t *file,
                    void (*progress)(int pct, void *ctx), void *ctx) {
    wchar_t host[256] = L"", path[2048] = L"";
    URL_COMPONENTS uc = {sizeof uc};
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) return 0;
    wchar_t ua[64];
    swprintf(ua, 64, L"BeanDreamsRecomp-updater/%hs", BDR_VER_STRING);
    HINTERNET s = WinHttpOpen(ua, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) s = WinHttpOpen(ua, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) return 0;
    WinHttpSetTimeouts(s, 10000, 10000, 15000, 30000);
    HINTERNET c = WinHttpConnect(s, host, uc.nPort, 0);
    HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : NULL;
    int status = 0;
    if (r && WinHttpSendRequest(r, L"Accept: application/vnd.github+json\r\n", (DWORD)-1, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(r, NULL)) {
        DWORD st = 0, sz = sizeof st, total = 0, tsz = sizeof total;
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz, WINHTTP_NO_HEADER_INDEX);
        if (!WinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &total, &tsz, WINHTTP_NO_HEADER_INDEX))
            total = 0;
        status = (int)st;
        FILE *f = file ? _wfopen(file, L"wb") : NULL;
        size_t cap = 1 << 16, n = 0;
        char *buf = file ? NULL : malloc(cap);
        char chunk[1 << 16];
        DWORD got;
        int ok = !file || f;
        while (ok && WinHttpReadData(r, chunk, sizeof chunk, &got) && got) {
            if (f) ok = fwrite(chunk, 1, got, f) == got;
            else {
                while (n + got + 1 > cap) buf = realloc(buf, cap *= 2);
                memcpy(buf + n, chunk, got);
            }
            n += got;
            if (progress && total) progress((int)(n * 100 / total), ctx);
        }
        if (f) fclose(f);
        if (!ok) status = 0;
        if (body) { if (buf) buf[n] = 0; *body = buf; } else free(buf);
        if (len) *len = n;
    }
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    return status;
}

/* Value of "key": "..." after position p in a JSON text (no escapes needed for tags and URLs). */
static int json_str(const char *p, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *k = strstr(p, pat);
    if (!k) return 0;
    k = strchr(k + strlen(pat), ':');
    if (!k) return 0;
    while (*++k == ' ') {}
    if (*k != '"') return 0;
    const char *e = strchr(++k, '"');
    if (!e || (size_t)(e - k) >= cap) return 0;
    memcpy(out, k, (size_t)(e - k));
    out[e - k] = 0;
    return 1;
}

static void parse_version(const char *s, int v[3]) {
    v[0] = v[1] = v[2] = 0;
    while (*s && (*s < '0' || *s > '9')) s++;
    sscanf(s, "%d.%d.%d", &v[0], &v[1], &v[2]);
}

int rt_update_check(RtUpdate *u) {
    memset(u, 0, sizeof *u);
    snprintf(u->current, sizeof u->current, "%s", BDR_VER_STRING);
    wchar_t url[512], env[400];
    if (GetEnvironmentVariableW(L"BDR_UPDATE_API", env, 400)) wcscpy(url, env);   /* testing */
    else swprintf(url, 512, L"https://api.github.com/repos/%ls/releases/latest", UPDATE_REPO);
    char *body = NULL;
    int st = http_get(url, &body, NULL, NULL, NULL, NULL);
    if (st == 404) { free(body); return u->state = RT_UPDATE_NO_RELEASES; }
    if (st != 200 || !body) { free(body); return u->state = RT_UPDATE_ERROR; }
    json_str(body, "tag_name", u->latest, sizeof u->latest);
    /* the first .zip asset */
    for (const char *p = body; (p = strstr(p, "\"browser_download_url\"")); p++) {
        char link[1024];
        if (json_str(p, "browser_download_url", link, sizeof link) && strstr(link, ".zip")) {
            snprintf(u->zip_url, sizeof u->zip_url, "%s", link);
            break;
        }
    }
    free(body);
    int a[3], b[3];
    parse_version(u->latest, a);
    parse_version(u->current, b);
    int newer = a[0] != b[0] ? a[0] > b[0] : a[1] != b[1] ? a[1] > b[1] : a[2] > b[2];
    return u->state = newer && u->zip_url[0] ? RT_UPDATE_AVAILABLE : RT_UPDATE_CURRENT;
}

/* ------------------------------------------------------------ applying */

static int is_kept(const wchar_t *rel) {
    static const wchar_t *keep[] = {L"game", L"bdr_settings.ini", L"screenshots", L"logs", L"update"};
    for (unsigned i = 0; i < sizeof keep / sizeof *keep; i++) {
        size_t n = wcslen(keep[i]);
        if (!_wcsnicmp(rel, keep[i], n) && (rel[n] == 0 || rel[n] == L'\\')) return 1;
    }
    return 0;
}

/* Copy every file under src (the unpacked release folder) to dst, recursively. */
static int copy_tree(const wchar_t *src, const wchar_t *dst, const wchar_t *rel, int *files) {
    wchar_t pat[MAX_PATH];
    swprintf(pat, MAX_PATH, L"%ls\\%ls%ls*", src, rel, *rel ? L"\\" : L"");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 1;
    int ok = 1;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        wchar_t r[MAX_PATH], from[MAX_PATH], to[MAX_PATH];
        swprintf(r, MAX_PATH, L"%ls%ls%ls", rel, *rel ? L"\\" : L"", fd.cFileName);
        if (is_kept(r)) continue;
        swprintf(from, MAX_PATH, L"%ls\\%ls", src, r);
        swprintf(to, MAX_PATH, L"%ls\\%ls", dst, r);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            CreateDirectoryW(to, NULL);
            ok &= copy_tree(src, dst, r, files);
        } else {
            if (GetFileAttributesW(to) != INVALID_FILE_ATTRIBUTES && !DeleteFileW(to)) {
                wchar_t old[MAX_PATH];   /* in use (this exe, its DLLs): move it aside */
                swprintf(old, MAX_PATH, L"%ls.old", to);
                DeleteFileW(old);
                MoveFileExW(to, old, MOVEFILE_REPLACE_EXISTING);
            }
            if (!MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) { ok = 0; rt_log("update: could not write %ls", to); }
            else (*files)++;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

static void remove_tree(const wchar_t *dir) {
    wchar_t pat[MAX_PATH];
    swprintf(pat, MAX_PATH, L"%ls\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            wchar_t p[MAX_PATH];
            swprintf(p, MAX_PATH, L"%ls\\%ls", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) remove_tree(p);
            else DeleteFileW(p);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir);
}

int rt_update_apply_zip(const wchar_t *zip, char *err, size_t cap) {
    const wchar_t *root = rt_exe_dir();
    wchar_t work[MAX_PATH], cmd[2048], sysdir[MAX_PATH];
    swprintf(work, MAX_PATH, L"%ls\\update", root);
    CreateDirectoryW(work, NULL);
    swprintf(work, MAX_PATH, L"%ls\\update\\unpacked", root);
    remove_tree(work);
    CreateDirectoryW(work, NULL);
    GetSystemDirectoryW(sysdir, MAX_PATH);
    swprintf(cmd, 2048, L"\"%ls\\tar.exe\" -xf \"%ls\" -C \"%ls\"", sysdir, zip, work);
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        set_err(err, cap, "Windows' tar.exe is missing, so the update can't be unpacked.");
        return 0;
    }
    DWORD code = 1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (code) { set_err(err, cap, "The downloaded update couldn't be unpacked."); return 0; }
    /* the zip holds one folder (BeanDreamsRecomp\) with the program in it */
    wchar_t src[MAX_PATH], exe[MAX_PATH];
    swprintf(src, MAX_PATH, L"%ls\\BeanDreamsRecomp", work);
    swprintf(exe, MAX_PATH, L"%ls\\BeanDreamsRecomp.exe", src);
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
        swprintf(exe, MAX_PATH, L"%ls\\BeanDreamsRecomp.exe", work);
        if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
            set_err(err, cap, "The downloaded update doesn't contain BeanDreamsRecomp.exe.");
            return 0;
        }
        wcscpy(src, work);
    }
    int files = 0;
    int ok = copy_tree(src, root, L"", &files);
    rt_log("update: %d files replaced%s", files, ok ? "" : " (some failed)");
    remove_tree(work);
    if (!ok) set_err(err, cap, "Some files couldn't be replaced. Close other copies of the game and try again.");
    return ok;
}

int rt_update_download_and_apply(const RtUpdate *u, void (*progress)(int pct, void *ctx), void *ctx, char *err, size_t cap) {
    wchar_t dir[MAX_PATH], zip[MAX_PATH], url[1024];
    swprintf(dir, MAX_PATH, L"%ls\\update", rt_exe_dir());
    CreateDirectoryW(dir, NULL);
    swprintf(zip, MAX_PATH, L"%ls\\download.zip", dir);
    MultiByteToWideChar(CP_UTF8, 0, u->zip_url, -1, url, 1024);
    int st = http_get(url, NULL, NULL, zip, progress, ctx);
    if (st != 200) {
        set_err(err, cap, st ? "The download failed (GitHub answered with an error)." : "The download failed. Check your connection.");
        DeleteFileW(zip);
        return 0;
    }
    int ok = rt_update_apply_zip(zip, err, cap);
    DeleteFileW(zip);
    RemoveDirectoryW(dir);
    return ok;
}

/* At start-up: remove files left aside by an update (they were in use then). */
void rt_update_cleanup(void) {
    wchar_t upd_dir[MAX_PATH];
    swprintf(upd_dir, MAX_PATH, L"%ls\\update", rt_exe_dir());
    remove_tree(upd_dir);   /* an interrupted or finished update's leftovers */
    const wchar_t *subdirs[] = {L"", L"\\sdk", L"\\python", L"\\toolchain\\bin"};
    for (unsigned i = 0; i < sizeof subdirs / sizeof *subdirs; i++) {
        wchar_t pat[MAX_PATH];
        swprintf(pat, MAX_PATH, L"%ls%ls\\*.old", rt_exe_dir(), subdirs[i]);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            wchar_t p[MAX_PATH];
            swprintf(p, MAX_PATH, L"%ls%ls\\%ls", rt_exe_dir(), subdirs[i], fd.cFileName);
            DeleteFileW(p);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}
