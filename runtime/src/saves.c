/* Save backups: game\save is copied to game\save-backups\YYYY-MM-DD HH.MM.SS when the game starts
 * (if it changed since the newest backup); the newest `keep` backups are kept. */
#define UNICODE
#define _UNICODE
#include "rt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

static void dir_path(wchar_t *out, const wchar_t *sub) { swprintf(out, MAX_PATH, L"%ls\\%ls", rt_game_dir(), sub); }

static int copy_dir(const wchar_t *from, const wchar_t *to) {
    wchar_t pat[MAX_PATH];
    swprintf(pat, MAX_PATH, L"%ls\\*", from);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    CreateDirectoryW(to, NULL);
    int n = 0;
    do {
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN)) continue;   /* skip .signature */
        wchar_t a[MAX_PATH], b[MAX_PATH];
        swprintf(a, MAX_PATH, L"%ls\\%ls", from, fd.cFileName);
        swprintf(b, MAX_PATH, L"%ls\\%ls", to, fd.cFileName);
        if (CopyFileW(a, b, FALSE)) n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

static void delete_dir(const wchar_t *dir) {
    wchar_t pat[MAX_PATH];
    swprintf(pat, MAX_PATH, L"%ls\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            wchar_t f[MAX_PATH];
            swprintf(f, MAX_PATH, L"%ls\\%ls", dir, fd.cFileName);
            DeleteFileW(f);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir);
}

/* Combined size + last write time of the files in a folder: a cheap "did it change" check. */
static uint64_t dir_signature(const wchar_t *dir) {
    wchar_t pat[MAX_PATH];
    swprintf(pat, MAX_PATH, L"%ls\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    uint64_t sig = 1469598103934665603ull;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        uint64_t v = ((uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow) ^ ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime);
        sig = (sig ^ v) * 1099511628211ull;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return sig;
}

static int cmp_desc(const void *a, const void *b) { return -wcscmp((const wchar_t *)a, (const wchar_t *)b); }

int rt_saves_list(wchar_t names[][64], int max) {
    wchar_t root[MAX_PATH], pat[MAX_PATH];
    dir_path(root, L"save-backups");
    swprintf(pat, MAX_PATH, L"%ls\\*", root);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    int n = 0;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
            if (n < max) wcsncpy(names[n++], fd.cFileName, 63);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    qsort(names, (size_t)n, sizeof names[0], cmp_desc);
    return n;
}

void rt_saves_backup(int keep) {
    wchar_t save[MAX_PATH], root[MAX_PATH], dst[MAX_PATH];
    dir_path(save, L"save");
    dir_path(root, L"save-backups");
    uint64_t sig = dir_signature(save);
    if (!sig) return;   /* nothing saved yet */
    CreateDirectoryW(root, NULL);
    static wchar_t names[256][64];
    int n = rt_saves_list(names, 256);
    if (n && keep) {   /* skip when unchanged since the newest backup (keep = 0: forced) */
        wchar_t newest[MAX_PATH];
        swprintf(newest, MAX_PATH, L"%ls\\%ls\\.signature", root, names[0]);
        FILE *f = _wfopen(newest, L"rb");
        uint64_t old = 0;
        if (f) { fread(&old, sizeof old, 1, f); fclose(f); }
        if (old == sig) return;
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    swprintf(dst, MAX_PATH, L"%ls\\%04d-%02d-%02d %02d.%02d.%02d", root, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    if (copy_dir(save, dst)) {
        wchar_t sigf[MAX_PATH];
        swprintf(sigf, MAX_PATH, L"%ls\\.signature", dst);
        FILE *f = _wfopen(sigf, L"wb");
        if (f) { fwrite(&sig, sizeof sig, 1, f); fclose(f); }
        SetFileAttributesW(sigf, FILE_ATTRIBUTE_HIDDEN);
        rt_log("saves: backed up to %ls", dst);
    }
    if (keep > 0) {
        n = rt_saves_list(names, 256);
        for (int i = keep; i < n; i++) {
            wchar_t old[MAX_PATH];
            swprintf(old, MAX_PATH, L"%ls\\%ls", root, names[i]);
            delete_dir(old);
        }
    }
}

int rt_saves_restore(const wchar_t *name) {
    wchar_t save[MAX_PATH], src[MAX_PATH];
    dir_path(save, L"save");
    swprintf(src, MAX_PATH, L"%ls\\save-backups\\%ls", rt_game_dir(), name);
    if (GetFileAttributesW(src) == INVALID_FILE_ATTRIBUTES) return 0;
    rt_saves_backup(0);
    delete_dir(save);
    return copy_dir(src, save) > 0;
}
