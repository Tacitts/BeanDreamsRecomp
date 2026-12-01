/* bionic libc stand-ins: stdio, file descriptors, filesystem, time, mmap, dynamic linking. */
#define _CRT_RAND_S
#include "rt.h"

#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <direct.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <windows.h>

/* ------------------------------------------------------------ paths
 * The game only ever sees POSIX-style paths under /bdr:
 *   /bdr/bundle.apk  -> the player's APK
 *   /bdr/save/...    -> the save folder
 *   /bdr/cwd/...     -> the host working directory
 * Relative paths resolve against the host working directory. Any other absolute path
 * (/proc, /system, ...) does not exist. Host paths are UTF-16. */

static wchar_t host_apk[1024], host_save[1024];

void rt_fs_init(const char *apk_host, const char *save_host) {
    MultiByteToWideChar(CP_UTF8, 0, apk_host, -1, host_apk, 1024);
    MultiByteToWideChar(CP_UTF8, 0, save_host, -1, host_save, 1024);
}

static int starts(const char *s, const char *prefix) {
    size_t n = strlen(prefix);
    return !strncmp(s, prefix, n) && (s[n] == 0 || s[n] == '/');
}

static wchar_t *wpath(const char *p, wchar_t *buf, int cap) {
    wchar_t rest[1024];
    buf[0] = 0;
    if (starts(p, "/bdr/bundle.apk")) {
        wcsncpy(buf, host_apk, (size_t)cap - 1);
    } else if (starts(p, "/bdr/save") || starts(p, "/bdr/cwd")) {
        int save = starts(p, "/bdr/save");
        const char *r = p + (save ? 9 : 8);
        MultiByteToWideChar(CP_UTF8, 0, r, -1, rest, 1024);
        if (save) _snwprintf(buf, (size_t)cap, L"%ls%ls", host_save, rest);
        else _snwprintf(buf, (size_t)cap, L".%ls", rest);
    } else if (p[0] == '/') {
        static int warned;
        if (warned++ < 20) rt_log("path outside the virtual filesystem: %s", p);
        wcscpy(buf, L"<<no such path>>");
    } else {
        MultiByteToWideChar(CP_UTF8, 0, p, -1, buf, cap);
    }
    buf[cap - 1] = 0;
    return buf;
}
#define WP(arg, name) wchar_t name[1024]; wpath(PTR(arg), name, 1024)

static void set_errno_from_host(void) { rt_set_errno(errno); }

/* ------------------------------------------------------------ stdio
 * Guest FILE* values are host FILE* pointers, except &__sF[0..2] (bionic's stdin/stdout/stderr). */

#define BIONIC_FILE_SIZE 152
uint8_t rt_sF[3 * BIONIC_FILE_SIZE] __attribute__((aligned(16)));

static FILE *hf(uint64_t g) {
    uint64_t b = (uint64_t)(uintptr_t)rt_sF;
    if (g >= b && g < b + sizeof rt_sF) {
        int i = (int)((g - b) / BIONIC_FILE_SIZE);
        return i == 0 ? stdin : i == 1 ? stdout : stderr;
    }
    return PTR(g);
}

void rt_stdio_init(void) {}

IMPORT(fopen) {
    WP(ARG(0), path);
    wchar_t mode[16];
    const char *m = PTR(ARG(1));
    int i = 0;
    for (; m[i] && i < 12; i++) mode[i] = (wchar_t)m[i];
    if (!strchr(m, 'b')) mode[i++] = L'b';  /* Android has no text mode */
    mode[i] = 0;
    FILE *f = _wfopen(path, mode);
    if (!f) set_errno_from_host();
    if (rt_verbose) rt_log("fopen(%s, %s) -> %p", (const char *)PTR(ARG(0)), m, (void *)f);
    RET(f);
}
IMPORT(fclose) { RET((int64_t)fclose(hf(ARG(0)))); }
IMPORT(fread) { RET(fread(PTR(ARG(0)), ARG(1), ARG(2), hf(ARG(3)))); }
IMPORT(fwrite) { RET(fwrite(PTR(ARG(0)), ARG(1), ARG(2), hf(ARG(3)))); }
IMPORT(fflush) { RET((int64_t)fflush(ARG(0) ? hf(ARG(0)) : NULL)); }
IMPORT(fseek) { RET((int64_t)_fseeki64(hf(ARG(0)), (int64_t)ARG(1), (int)ARG(2))); }
IMPORT(ftell) { RET((int64_t)_ftelli64(hf(ARG(0)))); }
IMPORT(feof) { RET((int64_t)feof(hf(ARG(0)))); }
IMPORT(ferror) { RET((int64_t)ferror(hf(ARG(0)))); }
IMPORT(fgetc) { RET((int64_t)fgetc(hf(ARG(0)))); }
IMPORT(getc) { RET((int64_t)getc(hf(ARG(0)))); }
IMPORT(ungetc) { RET((int64_t)ungetc((int)ARG(0), hf(ARG(1)))); }
IMPORT(fputc) { RET((int64_t)fputc((int)ARG(0), hf(ARG(1)))); }
IMPORT(vfprintf) {
    char buf[8192];
    RtArgs a; rt_args_valist(&a, c, ARG(2));
    int n = rt_vformat(buf, sizeof buf, PTR(ARG(1)), &a);
    FILE *f = hf(ARG(0));
    if (f == stdout || f == stderr) rt_log("[guest %s] %s", f == stdout ? "stdout" : "stderr", buf);
    else fwrite(buf, 1, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1, f);
    RET(n);
}
IMPORT(vprintf) {
    char buf[8192];
    RtArgs a; rt_args_valist(&a, c, ARG(1));
    int n = rt_vformat(buf, sizeof buf, PTR(ARG(0)), &a);
    rt_log("[guest stdout] %s", buf);
    RET(n);
}

/* ------------------------------------------------------------ file descriptors */

static int map_oflags(uint64_t f) {
    int o = _O_BINARY | (int)(f & 3);  /* O_RDONLY/O_WRONLY/O_RDWR match */
    if (f & 0100) o |= _O_CREAT;
    if (f & 0200) o |= _O_EXCL;
    if (f & 01000) o |= _O_TRUNC;
    if (f & 02000) o |= _O_APPEND;
    return o;
}

static int urandom_fd = -1;

IMPORT(open) {
    if (!strcmp(PTR(ARG(0)), "/dev/urandom") || !strcmp(PTR(ARG(0)), "/dev/random")) {
        /* reads on this fd are served from the OS random generator (see read()) */
        if (urandom_fd < 0) urandom_fd = _wopen(L"NUL", _O_RDONLY | _O_BINARY);
        RET((int64_t)urandom_fd);
        return;
    }
    WP(ARG(0), path);
    DWORD attr = GetFileAttributesW(path);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        /* Windows can't open directories as fds; hand out a harmless fd on NUL */
        RET((int64_t)_wopen(L"NUL", _O_RDONLY | _O_BINARY));
        return;
    }
    int fd = _wopen(path, map_oflags(ARG(1)), _S_IREAD | _S_IWRITE);
    if (fd < 0) set_errno_from_host();
    if (rt_verbose) rt_log("open(%s) -> %d", (const char *)PTR(ARG(0)), fd);
    RET((int64_t)fd);
}
IMPORT(close) {
    if ((int)ARG(0) == urandom_fd) { RET(0); return; }
    RET((int64_t)_close((int)ARG(0)));
}
IMPORT(read) {
    if ((int)ARG(0) == urandom_fd && urandom_fd >= 0) {
        uint8_t *p = PTR(ARG(1));
        for (size_t i = 0; i < ARG(2); i++) { unsigned v; rand_s(&v); p[i] = (uint8_t)v; }
        RET(ARG(2));
        return;
    }
    int64_t n = _read((int)ARG(0), PTR(ARG(1)), (unsigned)(ARG(2) > 0x7FFFFFFF ? 0x7FFFFFFF : ARG(2)));
    if (n < 0) set_errno_from_host();
    RET(n);
}
IMPORT(write) {
    int fd = (int)ARG(0);
    if (fd == 1 || fd == 2) {
        char buf[4096];
        size_t n = ARG(2) < sizeof buf - 1 ? ARG(2) : sizeof buf - 1;
        memcpy(buf, PTR(ARG(1)), n); buf[n] = 0;
        rt_log("[guest fd %d] %s", fd, buf);
        RET(ARG(2));
        return;
    }
    int64_t n = _write(fd, PTR(ARG(1)), (unsigned)(ARG(2) > 0x7FFFFFFF ? 0x7FFFFFFF : ARG(2)));
    if (n < 0) set_errno_from_host();
    RET(n);
}
IMPORT(lseek) { int64_t r = _lseeki64((int)ARG(0), (int64_t)ARG(1), (int)ARG(2)); if (r < 0) set_errno_from_host(); RET(r); }
IMPORT(fsync) { RET((int64_t)_commit((int)ARG(0))); }
IMPORT(ftruncate) { RET((int64_t)(_chsize_s((int)ARG(0), (int64_t)ARG(1)) ? -1 : 0)); }
IMPORT(fcntl) {
    /* fcntl(fd, cmd, arg). Only one process uses the save files, so advisory locks always succeed
     * and F_GETLK always reports "no conflicting lock" (struct flock.l_type = F_UNLCK). */
    if (rt_verbose) rt_log("fcntl(%d, %d, %#llx) lr %s", (int)ARG(0), (int)ARG(1), (unsigned long long)ARG(2), rt_symbol_name(c->x[30]));
    switch ((int)ARG(1)) {
    case 5: *(int16_t *)PTR(ARG(2)) = 2; RET(0); break;   /* F_GETLK -> F_UNLCK */
    case 6: case 7: RET(0); break;                         /* F_SETLK / F_SETLKW */
    case 1: case 3: RET(0); break;                         /* F_GETFD / F_GETFL */
    default: RET(0); break;                                /* F_SETFD / F_SETFL */
    }
}
IMPORT(fchown) { RET(0); }

/* bionic arm64 struct stat (128 bytes) */
static void fill_stat(uint8_t *st, const struct _stat64 *h) {
    memset(st, 0, 128);
    *(uint64_t *)(st + 0) = h->st_dev;
    *(uint64_t *)(st + 8) = h->st_ino;
    *(uint32_t *)(st + 16) = (uint32_t)h->st_mode | 0644;
    *(uint32_t *)(st + 20) = 1;
    *(int64_t *)(st + 48) = h->st_size;
    *(int32_t *)(st + 56) = 4096;
    *(int64_t *)(st + 64) = (h->st_size + 511) / 512;
    *(int64_t *)(st + 72) = h->st_atime;
    *(int64_t *)(st + 88) = h->st_mtime;
    *(int64_t *)(st + 104) = h->st_ctime;
}
/* Windows' stat reports inode 0 for every file, but SQLite (and others) identify files by
 * (st_dev, st_ino). Use the volume serial number and the NTFS file index instead. */
static void fill_ids(uint8_t *st, HANDLE h) {
    BY_HANDLE_FILE_INFORMATION fi;
    if (h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &fi)) {
        *(uint64_t *)(st + 0) = fi.dwVolumeSerialNumber;
        *(uint64_t *)(st + 8) = ((uint64_t)fi.nFileIndexHigh << 32) | fi.nFileIndexLow;
        *(uint32_t *)(st + 20) = fi.nNumberOfLinks;
    }
}
static void do_stat(CPU *c) {
    WP(ARG(0), path);
    size_t n = wcslen(path);
    while (n > 3 && (path[n - 1] == L'/' || path[n - 1] == L'\\')) path[--n] = 0;  /* _wstat rejects trailing slashes */
    struct _stat64 h;
    if (_wstat64(path, &h)) { set_errno_from_host(); RET(-1); return; }
    fill_stat(PTR(ARG(1)), &h);
    HANDLE fh = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS, NULL);
    fill_ids(PTR(ARG(1)), fh);
    if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh);
    RET(0);
}
IMPORT(stat) { do_stat(c); }
IMPORT(lstat) { do_stat(c); }
IMPORT(fstat) {
    struct _stat64 h;
    if (_fstat64((int)ARG(0), &h)) { set_errno_from_host(); RET(-1); return; }
    fill_stat(PTR(ARG(1)), &h);
    fill_ids(PTR(ARG(1)), (HANDLE)_get_osfhandle((int)ARG(0)));
    RET(0);
}
IMPORT(statfs) {
    uint64_t *s = PTR(ARG(1));
    memset(s, 0, 120);
    s[1] = 4096; s[2] = s[3] = s[4] = 1ull << 28; s[5] = s[6] = 1u << 20; s[8] = 255; s[9] = 4096;
    RET(0);
}
IMPORT(access) {
    WP(ARG(0), path);
    int r = _waccess(path, (int)ARG(1) & 6);
    if (r) set_errno_from_host();
    RET((int64_t)r);
}
IMPORT(mkdir) { WP(ARG(0), path); int r = _wmkdir(path); if (r) set_errno_from_host(); RET((int64_t)r); }
IMPORT(rmdir) { WP(ARG(0), path); int r = _wrmdir(path); if (r) set_errno_from_host(); RET((int64_t)r); }
IMPORT(unlink) { WP(ARG(0), path); int r = _wunlink(path); if (r) set_errno_from_host(); RET((int64_t)r); }
IMPORT(rename) {
    WP(ARG(0), from); WP(ARG(1), to);
    BOOL ok = MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING);
    if (!ok) rt_set_errno(EACCES);
    RET(ok ? 0 : -1);
}
IMPORT(chdir) { rt_log("chdir(%s) ignored", (const char *)PTR(ARG(0))); RET(0); }
IMPORT(getcwd) {
    if (ARG(1) < 9) { rt_set_errno(ERANGE); RET(0); return; }
    strcpy(PTR(ARG(0)), "/bdr/cwd");
    RET(ARG(0));
}
IMPORT(chmod) { RET(0); }
IMPORT(umask) { RET(022); }
IMPORT(truncate) {
    WP(ARG(0), path);
    int fd = _wopen(path, _O_RDWR | _O_BINARY);
    if (fd < 0) { set_errno_from_host(); RET(-1); return; }
    int r = _chsize_s(fd, (int64_t)ARG(1)) ? -1 : 0;
    _close(fd);
    RET(r);
}
IMPORT(link) { rt_set_errno(EPERM); RET(-1); }
IMPORT(symlink) { rt_set_errno(EPERM); RET(-1); }
IMPORT(readlink) { rt_set_errno(EINVAL); RET(-1); }
IMPORT(utime) { RET(0); }
IMPORT(utimes) { RET(0); }

/* ------------------------------------------------------------ directories (bionic struct dirent) */

typedef struct {
    HANDLE h;
    WIN32_FIND_DATAW fd;
    int first, done;
    uint8_t ent[19 + 256 + 5];
} GDir;

IMPORT(opendir) {
    wchar_t pat[1100];
    wpath(PTR(ARG(0)), pat, 1024);
    size_t pl = wcslen(pat);
    while (pl && (pat[pl - 1] == L'/' || pat[pl - 1] == L'\\')) pat[--pl] = 0;
    wcscat(pat, L"/*");
    GDir *d = calloc(1, sizeof *d);
    d->h = FindFirstFileW(pat, &d->fd);
    if (d->h == INVALID_HANDLE_VALUE) { free(d); rt_set_errno(ENOENT); RET(0); return; }
    d->first = 1;
    RET(d);
}
static uint8_t *next_ent(GDir *d) {
    if (d->done) return NULL;
    if (!d->first && !FindNextFileW(d->h, &d->fd)) { d->done = 1; return NULL; }
    d->first = 0;
    memset(d->ent, 0, sizeof d->ent);
    *(uint16_t *)(d->ent + 16) = (uint16_t)sizeof d->ent;
    d->ent[18] = (d->fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 4 : 8;
    WideCharToMultiByte(CP_UTF8, 0, d->fd.cFileName, -1, (char *)d->ent + 19, 256, NULL, NULL);
    return d->ent;
}
IMPORT(readdir) { RET(next_ent(PTR(ARG(0)))); }
IMPORT(readdir_r) {
    uint8_t *e = next_ent(PTR(ARG(0)));
    if (e) memcpy(PTR(ARG(1)), e, 19 + 256);
    *(uint64_t *)PTR(ARG(2)) = e ? ARG(1) : 0;
    RET(0);
}
IMPORT(closedir) { GDir *d = PTR(ARG(0)); FindClose(d->h); free(d); RET(0); }

/* ------------------------------------------------------------ time */

static int64_t unix_time_us(void) {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (int64_t)(t / 10) - 11644473600000000ll;
}
IMPORT(gettimeofday) {
    if (ARG(0)) {
        int64_t us = unix_time_us();
        int64_t *tv = PTR(ARG(0));
        tv[0] = us / 1000000; tv[1] = us % 1000000;
    }
    RET(0);
}
IMPORT(time) {
    int64_t t = unix_time_us() / 1000000;
    if (ARG(0)) *(int64_t *)PTR(ARG(0)) = t;
    RET(t);
}
IMPORT(nanosleep) {
    const int64_t *ts = PTR(ARG(0));
    Sleep((DWORD)(ts[0] * 1000 + ts[1] / 1000000));
    if (ARG(1)) memset(PTR(ARG(1)), 0, 16);
    RET(0);
}
IMPORT(sleep) { Sleep((DWORD)ARG(0) * 1000); RET(0); }

/* bionic struct tm: 9 ints, long tm_gmtoff, const char *tm_zone (56 bytes) */
static void to_guest_tm(uint8_t *g, const struct tm *h, long gmtoff) {
    int32_t *i = (int32_t *)g;
    i[0] = h->tm_sec; i[1] = h->tm_min; i[2] = h->tm_hour; i[3] = h->tm_mday; i[4] = h->tm_mon;
    i[5] = h->tm_year; i[6] = h->tm_wday; i[7] = h->tm_yday; i[8] = h->tm_isdst;
    *(int64_t *)(g + 40) = gmtoff;
    static char utc[] = "UTC";
    *(uint64_t *)(g + 48) = (uint64_t)(uintptr_t)utc;
}
static void from_guest_tm(struct tm *h, const uint8_t *g) {
    const int32_t *i = (const int32_t *)g;
    memset(h, 0, sizeof *h);
    h->tm_sec = i[0]; h->tm_min = i[1]; h->tm_hour = i[2]; h->tm_mday = i[3]; h->tm_mon = i[4];
    h->tm_year = i[5]; h->tm_wday = i[6]; h->tm_yday = i[7]; h->tm_isdst = i[8];
}
IMPORT(localtime_r) {
    __time64_t t = *(int64_t *)PTR(ARG(0));
    struct tm h;
    _localtime64_s(&h, &t);
    to_guest_tm(PTR(ARG(1)), &h, 0);
    RET(ARG(1));
}
IMPORT(localtime) {
    static __thread uint8_t g[56];
    __time64_t t = *(int64_t *)PTR(ARG(0));
    struct tm h;
    _localtime64_s(&h, &t);
    to_guest_tm(g, &h, 0);
    RET(g);
}
IMPORT(gmtime_r) {
    __time64_t t = *(int64_t *)PTR(ARG(0));
    struct tm h;
    _gmtime64_s(&h, &t);
    to_guest_tm(PTR(ARG(1)), &h, 0);
    RET(ARG(1));
}
IMPORT(strftime) {
    struct tm h;
    from_guest_tm(&h, PTR(ARG(3)));
    RET(strftime(PTR(ARG(0)), ARG(1), PTR(ARG(2)), &h));
}

/* ------------------------------------------------------------ mmap */

IMPORT(mmap) {
    size_t len = ARG(1);
    uint64_t flags = ARG(3);
    int fd = (int)ARG(4);
    void *p = VirtualAlloc(NULL, len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) { rt_set_errno(ENOMEM); RET((uint64_t)-1); return; }
    if (!(flags & 0x20) && fd >= 0) {  /* not MAP_ANONYMOUS: read the file contents */
        int64_t old = _lseeki64(fd, 0, SEEK_CUR);
        _lseeki64(fd, (int64_t)ARG(5), SEEK_SET);
        size_t got = 0;
        while (got < len) {
            int r = _read(fd, (char *)p + got, (unsigned)(len - got > 0x40000000 ? 0x40000000 : len - got));
            if (r <= 0) break;
            got += (size_t)r;
        }
        _lseeki64(fd, old, SEEK_SET);
    }
    RET(p);
}
IMPORT(munmap) {
    if (!VirtualFree(PTR(ARG(0)), 0, MEM_RELEASE)) rt_log("munmap(%p) of a partial mapping ignored", PTR(ARG(0)));
    RET(0);
}

/* ------------------------------------------------------------ dynamic linking */

IMPORT(dlopen) {
    rt_log("dlopen(%s)", ARG(0) ? (const char *)PTR(ARG(0)) : "NULL");
    RET(0x1000);
}
IMPORT(dlsym) {
    const char *name = PTR(ARG(1));
    uint64_t a = rt_import_addr(name);
    if (!a) a = rt_symbol(name);
    rt_log("dlsym(%s) -> %#llx", name, (unsigned long long)a);
    RET(a);
}
IMPORT(dlclose) { RET(0); }
IMPORT(dlerror) { RET(0); }
IMPORT(dl_iterate_phdr) {
    /* struct dl_phdr_info { Elf64_Addr dlpi_addr; const char *dlpi_name; const Elf64_Phdr *dlpi_phdr; Elf64_Half dlpi_phnum; ... } */
    static uint8_t info[64];
    static char name[] = "libKumoGame.so";
    uint8_t *img = PTR(rt_img.base);
    *(uint64_t *)(info + 0) = rt_img.base;
    *(uint64_t *)(info + 8) = (uint64_t)(uintptr_t)name;
    *(uint64_t *)(info + 16) = rt_img.base + *(uint64_t *)(img + 0x20);
    *(uint16_t *)(info + 24) = *(uint16_t *)(img + 0x38);
    RET(rt_call(ARG(0), 3, (uint64_t)(uintptr_t)info, (uint64_t)sizeof info, ARG(1)));
}

