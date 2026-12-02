/* bionic libc stand-ins: stdio, file descriptors, filesystem, time, mmap, dynamic linking.
 * Host calls go through the small h_* layer below: the CRT's wide-character functions on Windows,
 * POSIX elsewhere. Host paths are UTF-8. */
#define _CRT_RAND_S
#include "rt.h"
#include "os.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <SDL3/SDL.h>
#ifdef _WIN32
#include <io.h>
#include <direct.h>
#include <windows.h>
#else
#include <dirent.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

/* ------------------------------------------------------------ host layer */

typedef struct { int64_t size, atime, mtime, ctime; uint64_t dev, ino; uint32_t mode, nlink; } HStat;

#ifdef _WIN32
static void wide(const char *s, wchar_t *w, int cap) { MultiByteToWideChar(CP_UTF8, 0, s, -1, w, cap); w[cap - 1] = 0; }
#define W(name, src) wchar_t name[OS_PATH]; wide(src, name, OS_PATH)
static int h_open(const char *p, int flags, int create) { W(w, p); return _wopen(w, flags | _O_BINARY, create ? _S_IREAD | _S_IWRITE : 0); }
static int h_open_null(void) { return _wopen(L"NUL", _O_RDONLY | _O_BINARY); }
static int h_close(int fd) { return _close(fd); }
static int64_t h_read(int fd, void *b, size_t n) { return _read(fd, b, (unsigned)(n > 0x7FFFFFFF ? 0x7FFFFFFF : n)); }
static int64_t h_write(int fd, const void *b, size_t n) { return _write(fd, b, (unsigned)(n > 0x7FFFFFFF ? 0x7FFFFFFF : n)); }
static int64_t h_lseek(int fd, int64_t off, int whence) { return _lseeki64(fd, off, whence); }
static int h_fsync(int fd) { return _commit(fd); }
static int h_ftruncate(int fd, int64_t len) { return _chsize_s(fd, len) ? -1 : 0; }
static int h_access(const char *p, int mode) { W(w, p); return _waccess(w, mode & 6); }
static int h_mkdir(const char *p) { W(w, p); return _wmkdir(w); }
static int h_rmdir(const char *p) { W(w, p); return _wrmdir(w); }
static int h_unlink(const char *p) { W(w, p); return _wunlink(w); }
static int h_rename(const char *a, const char *b) {
    W(wa, a);
    W(wb, b);
    if (MoveFileExW(wa, wb, MOVEFILE_REPLACE_EXISTING)) return 0;
    errno = EACCES;
    return -1;
}
static int h_is_dir(const char *p) { W(w, p); DWORD a = GetFileAttributesW(w); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
static void fill_hstat(HStat *o, const struct _stat64 *h) {
    o->size = h->st_size; o->atime = h->st_atime; o->mtime = h->st_mtime; o->ctime = h->st_ctime;
    o->dev = h->st_dev; o->ino = h->st_ino; o->mode = (uint32_t)h->st_mode; o->nlink = 1;
}
/* Windows' stat reports inode 0 for every file, but SQLite (and others) identify files by
 * (st_dev, st_ino). Use the volume serial number and the NTFS file index instead. */
static void fill_ids(HStat *o, HANDLE h) {
    BY_HANDLE_FILE_INFORMATION fi;
    if (h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &fi)) {
        o->dev = fi.dwVolumeSerialNumber;
        o->ino = ((uint64_t)fi.nFileIndexHigh << 32) | fi.nFileIndexLow;
        o->nlink = fi.nNumberOfLinks;
    }
}
static int h_stat(const char *p, HStat *o) {
    W(w, p);
    size_t n = wcslen(w);
    while (n > 3 && (w[n - 1] == L'/' || w[n - 1] == L'\\')) w[--n] = 0;  /* _wstat rejects trailing slashes */
    struct _stat64 h;
    if (_wstat64(w, &h)) return -1;
    fill_hstat(o, &h);
    HANDLE fh = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS, NULL);
    fill_ids(o, fh);
    if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh);
    return 0;
}
static int h_fstat(int fd, HStat *o) {
    struct _stat64 h;
    if (_fstat64(fd, &h)) return -1;
    fill_hstat(o, &h);
    fill_ids(o, (HANDLE)_get_osfhandle(fd));
    return 0;
}
static void h_random(uint8_t *p, size_t n) { for (size_t i = 0; i < n; i++) { unsigned v; rand_s(&v); p[i] = (uint8_t)v; } }
static void *h_map(size_t len) { return VirtualAlloc(NULL, len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }
static int h_unmap(void *p, size_t len) { (void)len; return VirtualFree(p, 0, MEM_RELEASE) ? 0 : -1; }
static int h_localtime(int64_t t, struct tm *o) { __time64_t x = t; return _localtime64_s(o, &x) ? -1 : 0; }
static int h_gmtime(int64_t t, struct tm *o) { __time64_t x = t; return _gmtime64_s(o, &x) ? -1 : 0; }
static int h_fseek(FILE *f, int64_t off, int whence) { return _fseeki64(f, off, whence); }
static int64_t h_ftell(FILE *f) { return _ftelli64(f); }
#define H_O_CREAT _O_CREAT
#define H_O_EXCL _O_EXCL
#define H_O_TRUNC _O_TRUNC
#define H_O_APPEND _O_APPEND
#else
static int h_open(const char *p, int flags, int create) { return open(p, flags | O_CLOEXEC, create ? 0644 : 0); }
static int h_open_null(void) { return open("/dev/null", O_RDONLY | O_CLOEXEC); }
static int h_close(int fd) { return close(fd); }
static int64_t h_read(int fd, void *b, size_t n) { return read(fd, b, n); }
static int64_t h_write(int fd, const void *b, size_t n) { return write(fd, b, n); }
static int64_t h_lseek(int fd, int64_t off, int whence) { return lseek(fd, off, whence); }
static int h_fsync(int fd) { return fsync(fd); }
static int h_ftruncate(int fd, int64_t len) { return ftruncate(fd, len); }
static int h_access(const char *p, int mode) { return access(p, mode & 6); }
static int h_mkdir(const char *p) { return mkdir(p, 0755); }
static int h_rmdir(const char *p) { return rmdir(p); }
static int h_unlink(const char *p) { return unlink(p); }
static int h_rename(const char *a, const char *b) { return rename(a, b); }
static int h_is_dir(const char *p) { struct stat st; return !stat(p, &st) && S_ISDIR(st.st_mode); }
static void fill_hstat(HStat *o, const struct stat *h) {
    o->size = h->st_size; o->atime = h->st_atime; o->mtime = h->st_mtime; o->ctime = h->st_ctime;
    o->dev = (uint64_t)h->st_dev; o->ino = (uint64_t)h->st_ino; o->mode = (uint32_t)h->st_mode; o->nlink = (uint32_t)h->st_nlink;
}
static int h_stat(const char *p, HStat *o) { struct stat h; if (stat(p, &h)) return -1; fill_hstat(o, &h); return 0; }
static int h_fstat(int fd, HStat *o) { struct stat h; if (fstat(fd, &h)) return -1; fill_hstat(o, &h); return 0; }
static void h_random(uint8_t *p, size_t n) {
    static int fd = -1;
    if (fd < 0) fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    size_t got = 0;
    while (fd >= 0 && got < n) { ssize_t r = read(fd, p + got, n - got); if (r <= 0) break; got += (size_t)r; }
    for (; got < n; got++) p[got] = (uint8_t)SDL_rand(256);
}
static void *h_map(size_t len) { void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); return p == MAP_FAILED ? NULL : p; }
static int h_unmap(void *p, size_t len) { return munmap(p, len); }
static int h_localtime(int64_t t, struct tm *o) { time_t x = (time_t)t; return localtime_r(&x, o) ? 0 : -1; }
static int h_gmtime(int64_t t, struct tm *o) { time_t x = (time_t)t; return gmtime_r(&x, o) ? 0 : -1; }
static int h_fseek(FILE *f, int64_t off, int whence) { return fseeko(f, (off_t)off, whence); }
static int64_t h_ftell(FILE *f) { return (int64_t)ftello(f); }
#define H_O_CREAT O_CREAT
#define H_O_EXCL O_EXCL
#define H_O_TRUNC O_TRUNC
#define H_O_APPEND O_APPEND
#endif

/* ------------------------------------------------------------ paths
 * The game only ever sees POSIX-style paths under /bdr:
 *   /bdr/bundle.apk  -> the player's APK
 *   /bdr/save/...    -> the save folder
 *   /bdr/cwd/...     -> the host working directory
 * Relative paths resolve against the host working directory. Any other absolute path
 * (/proc, /system, ...) does not exist. */

static char host_apk[OS_PATH], host_save[OS_PATH];

void rt_fs_init(const char *apk_host, const char *save_host) {
    snprintf(host_apk, sizeof host_apk, "%s", apk_host);
    snprintf(host_save, sizeof host_save, "%s", save_host);
}

static int starts(const char *s, const char *prefix) {
    size_t n = strlen(prefix);
    return !strncmp(s, prefix, n) && (s[n] == 0 || s[n] == '/');
}

static char *hpath(const char *p, char *buf, size_t cap) {
    if (starts(p, "/bdr/bundle.apk")) snprintf(buf, cap, "%s", host_apk);
    else if (starts(p, "/bdr/save")) snprintf(buf, cap, "%s%s", host_save, p + 9);
    else if (starts(p, "/bdr/cwd")) snprintf(buf, cap, ".%s", p + 8);
    else if (p[0] == '/') {
        static int warned;
        if (warned++ < 20) rt_log("path outside the virtual filesystem: %s", p);
        snprintf(buf, cap, "%s", "<<no such path>>");
    } else snprintf(buf, cap, "%s", p);
    return buf;
}
#define WP(arg, name) char name[OS_PATH]; hpath(PTR(arg), name, sizeof name)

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
    char mode[16];
    const char *m = PTR(ARG(1));
    snprintf(mode, sizeof mode, "%.12s%s", m, strchr(m, 'b') ? "" : "b");   /* Android has no text mode */
    FILE *f = os_fopen(path, mode);
    if (!f) set_errno_from_host();
    if (rt_verbose) rt_log("fopen(%s, %s) -> %p", (const char *)PTR(ARG(0)), m, (void *)f);
    RET(f);
}
IMPORT(fclose) { RET((int64_t)fclose(hf(ARG(0)))); }
IMPORT(fread) { RET(fread(PTR(ARG(0)), ARG(1), ARG(2), hf(ARG(3)))); }
IMPORT(fwrite) { RET(fwrite(PTR(ARG(0)), ARG(1), ARG(2), hf(ARG(3)))); }
IMPORT(fflush) { RET((int64_t)fflush(ARG(0) ? hf(ARG(0)) : NULL)); }
IMPORT(fseek) { RET((int64_t)h_fseek(hf(ARG(0)), (int64_t)ARG(1), (int)ARG(2))); }
IMPORT(ftell) { RET(h_ftell(hf(ARG(0)))); }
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
    int o = (int)(f & 3);  /* O_RDONLY/O_WRONLY/O_RDWR match */
    if (f & 0100) o |= H_O_CREAT;
    if (f & 0200) o |= H_O_EXCL;
    if (f & 01000) o |= H_O_TRUNC;
    if (f & 02000) o |= H_O_APPEND;
    return o;
}

static int urandom_fd = -1;

IMPORT(open) {
    if (!strcmp(PTR(ARG(0)), "/dev/urandom") || !strcmp(PTR(ARG(0)), "/dev/random")) {
        /* reads on this fd are served from the OS random generator (see read()) */
        if (urandom_fd < 0) urandom_fd = h_open_null();
        RET((int64_t)urandom_fd);
        return;
    }
    WP(ARG(0), path);
    if (h_is_dir(path)) {
        /* directories can't be opened as fds everywhere; hand out a harmless fd on the null device */
        RET((int64_t)h_open_null());
        return;
    }
    int fd = h_open(path, map_oflags(ARG(1)), (ARG(1) & 0100) != 0);
    if (fd < 0) set_errno_from_host();
    if (rt_verbose) rt_log("open(%s) -> %d", (const char *)PTR(ARG(0)), fd);
    RET((int64_t)fd);
}
IMPORT(close) {
    if ((int)ARG(0) == urandom_fd) { RET(0); return; }
    RET((int64_t)h_close((int)ARG(0)));
}
IMPORT(read) {
    if ((int)ARG(0) == urandom_fd && urandom_fd >= 0) {
        h_random(PTR(ARG(1)), ARG(2));
        RET(ARG(2));
        return;
    }
    int64_t n = h_read((int)ARG(0), PTR(ARG(1)), ARG(2));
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
    int64_t n = h_write(fd, PTR(ARG(1)), ARG(2));
    if (n < 0) set_errno_from_host();
    RET(n);
}
IMPORT(lseek) { int64_t r = h_lseek((int)ARG(0), (int64_t)ARG(1), (int)ARG(2)); if (r < 0) set_errno_from_host(); RET(r); }
IMPORT(fsync) { RET((int64_t)h_fsync((int)ARG(0))); }
IMPORT(ftruncate) { RET((int64_t)h_ftruncate((int)ARG(0), (int64_t)ARG(1))); }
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
static void fill_stat(uint8_t *st, const HStat *h) {
    memset(st, 0, 128);
    *(uint64_t *)(st + 0) = h->dev;
    *(uint64_t *)(st + 8) = h->ino;
    *(uint32_t *)(st + 16) = h->mode | 0644;
    *(uint32_t *)(st + 20) = h->nlink;
    *(int64_t *)(st + 48) = h->size;
    *(int32_t *)(st + 56) = 4096;
    *(int64_t *)(st + 64) = (h->size + 511) / 512;
    *(int64_t *)(st + 72) = h->atime;
    *(int64_t *)(st + 88) = h->mtime;
    *(int64_t *)(st + 104) = h->ctime;
}
static void do_stat(CPU *c) {
    WP(ARG(0), path);
    HStat h;
    if (h_stat(path, &h)) { set_errno_from_host(); RET(-1); return; }
    fill_stat(PTR(ARG(1)), &h);
    RET(0);
}
IMPORT(stat) { do_stat(c); }
IMPORT(lstat) { do_stat(c); }
IMPORT(fstat) {
    HStat h;
    if (h_fstat((int)ARG(0), &h)) { set_errno_from_host(); RET(-1); return; }
    fill_stat(PTR(ARG(1)), &h);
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
    int r = h_access(path, (int)ARG(1));
    if (r) set_errno_from_host();
    RET((int64_t)r);
}
IMPORT(mkdir) { WP(ARG(0), path); int r = h_mkdir(path); if (r) set_errno_from_host(); RET((int64_t)r); }
IMPORT(rmdir) { WP(ARG(0), path); int r = h_rmdir(path); if (r) set_errno_from_host(); RET((int64_t)r); }
IMPORT(unlink) { WP(ARG(0), path); int r = h_unlink(path); if (r) set_errno_from_host(); RET((int64_t)r); }
IMPORT(rename) {
    WP(ARG(0), from);
    WP(ARG(1), to);
    int r = h_rename(from, to);
    if (r) set_errno_from_host();
    RET(r);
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
    int fd = h_open(path, 2 /* O_RDWR */, 0);
    if (fd < 0) { set_errno_from_host(); RET(-1); return; }
    int r = h_ftruncate(fd, (int64_t)ARG(1));
    h_close(fd);
    RET(r);
}
IMPORT(link) { rt_set_errno(EPERM); RET(-1); }
IMPORT(symlink) { rt_set_errno(EPERM); RET(-1); }
IMPORT(readlink) { rt_set_errno(EINVAL); RET(-1); }
IMPORT(utime) { RET(0); }
IMPORT(utimes) { RET(0); }

/* ------------------------------------------------------------ directories (bionic struct dirent) */

#ifdef _WIN32
typedef struct {
    HANDLE h;
    WIN32_FIND_DATAW fd;
    int first, done;
    uint8_t ent[19 + 256 + 5];
} GDir;

static GDir *dir_open(const char *path) {
    wchar_t pat[OS_PATH + 4];
    wide(path, pat, OS_PATH);
    size_t pl = wcslen(pat);
    while (pl && (pat[pl - 1] == L'/' || pat[pl - 1] == L'\\')) pat[--pl] = 0;
    wcscat(pat, L"/*");
    GDir *d = calloc(1, sizeof *d);
    d->h = FindFirstFileW(pat, &d->fd);
    if (d->h == INVALID_HANDLE_VALUE) { free(d); return NULL; }
    d->first = 1;
    return d;
}
static int dir_next(GDir *d, char *name, int *is_dir) {
    if (d->done) return 0;
    if (!d->first && !FindNextFileW(d->h, &d->fd)) { d->done = 1; return 0; }
    d->first = 0;
    *is_dir = (d->fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    WideCharToMultiByte(CP_UTF8, 0, d->fd.cFileName, -1, name, 256, NULL, NULL);
    return 1;
}
static void dir_close(GDir *d) { FindClose(d->h); free(d); }
#else
typedef struct {
    DIR *h;
    char path[OS_PATH];
    uint8_t ent[19 + 256 + 5];
} GDir;

static GDir *dir_open(const char *path) {
    DIR *h = opendir(path);
    if (!h) return NULL;
    GDir *d = calloc(1, sizeof *d);
    d->h = h;
    snprintf(d->path, sizeof d->path, "%s", path);
    return d;
}
static int dir_next(GDir *d, char *name, int *is_dir) {
    struct dirent *e = readdir(d->h);
    if (!e) return 0;
    snprintf(name, 256, "%s", e->d_name);
    if (e->d_type == DT_UNKNOWN) {
        char full[OS_PATH];
        snprintf(full, sizeof full, "%s/%s", d->path, e->d_name);
        *is_dir = h_is_dir(full);
    } else *is_dir = e->d_type == DT_DIR;
    return 1;
}
static void dir_close(GDir *d) { closedir(d->h); free(d); }
#endif

IMPORT(opendir) {
    WP(ARG(0), path);
    GDir *d = dir_open(path);
    if (!d) { rt_set_errno(ENOENT); RET(0); return; }
    RET(d);
}
static uint8_t *next_ent(GDir *d) {
    char name[256];
    int is_dir;
    if (!dir_next(d, name, &is_dir)) return NULL;
    memset(d->ent, 0, sizeof d->ent);
    *(uint16_t *)(d->ent + 16) = (uint16_t)sizeof d->ent;
    d->ent[18] = is_dir ? 4 : 8;
    snprintf((char *)d->ent + 19, 256, "%s", name);
    return d->ent;
}
IMPORT(readdir) { RET(next_ent(PTR(ARG(0)))); }
IMPORT(readdir_r) {
    uint8_t *e = next_ent(PTR(ARG(0)));
    if (e) memcpy(PTR(ARG(1)), e, 19 + 256);
    *(uint64_t *)PTR(ARG(2)) = e ? ARG(1) : 0;
    RET(0);
}
IMPORT(closedir) { dir_close(PTR(ARG(0))); RET(0); }

/* ------------------------------------------------------------ time */

static int64_t unix_time_us(void) {
    SDL_Time t = 0;
    SDL_GetCurrentTime(&t);   /* nanoseconds since 1970 */
    return t / 1000;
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
    SDL_DelayNS((Uint64)(ts[0] * 1000000000ll + ts[1]));
    if (ARG(1)) memset(PTR(ARG(1)), 0, 16);
    RET(0);
}
IMPORT(sleep) { SDL_Delay((Uint32)ARG(0) * 1000); RET(0); }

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
    struct tm h;
    h_localtime(*(int64_t *)PTR(ARG(0)), &h);
    to_guest_tm(PTR(ARG(1)), &h, 0);
    RET(ARG(1));
}
IMPORT(localtime) {
    static __thread uint8_t g[56];
    struct tm h;
    h_localtime(*(int64_t *)PTR(ARG(0)), &h);
    to_guest_tm(g, &h, 0);
    RET(g);
}
IMPORT(gmtime_r) {
    struct tm h;
    h_gmtime(*(int64_t *)PTR(ARG(0)), &h);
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
    void *p = h_map(len);
    if (!p) { rt_set_errno(ENOMEM); RET((uint64_t)-1); return; }
    if (!(flags & 0x20) && fd >= 0) {  /* not MAP_ANONYMOUS: read the file contents */
        int64_t old = h_lseek(fd, 0, SEEK_CUR);
        h_lseek(fd, (int64_t)ARG(5), SEEK_SET);
        size_t got = 0;
        while (got < len) {
            int64_t r = h_read(fd, (char *)p + got, len - got > 0x40000000 ? 0x40000000 : len - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        h_lseek(fd, old, SEEK_SET);
    }
    RET(p);
}
IMPORT(munmap) {
    if (h_unmap(PTR(ARG(0)), ARG(1))) rt_log("munmap(%p) of a partial mapping ignored", PTR(ARG(0)));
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
