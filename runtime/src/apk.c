/* Minimal APK (zip) reader for the platform layer: audio and video files are stored
 * uncompressed, so entries are read straight from their offset. */
#include "rt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>
#include "os.h"
#ifdef _WIN32
#define fseek64 _fseeki64
#define ftell64 _ftelli64
#else
#define fseek64 fseeko
#define ftell64 ftello
#endif

typedef struct { char *name; uint64_t offset, size; uint16_t method; } ZipEntry;

static char apk_path[OS_PATH];
static ZipEntry *entries;
static int n_entries;
static SDL_Mutex *apk_lock;

static FILE *open_apk(void) { return os_fopen(apk_path, "rb"); }

void rt_apk_init(const char *host_apk_utf8) {
    static int lock_ready;
    if (!lock_ready) { apk_lock = SDL_CreateMutex(); lock_ready = 1; }
    if (entries) {   /* opened before (e.g. for the window icon): start over */
        for (int i = 0; i < n_entries; i++) free(entries[i].name);
        free(entries);
        entries = NULL;
        n_entries = 0;
    }
    snprintf(apk_path, sizeof apk_path, "%s", host_apk_utf8);
    FILE *f = open_apk();
    if (!f) rt_fatal("cannot open the APK");
    fseek64(f, 0, SEEK_END);
    int64_t size = ftell64(f);
    /* find the end-of-central-directory record in the last 64 KB */
    int64_t tail = size < 66000 ? size : 66000;
    uint8_t *buf = malloc((size_t)tail);
    fseek64(f, size - tail, SEEK_SET);
    fread(buf, 1, (size_t)tail, f);
    int64_t eocd = -1;
    for (int64_t i = tail - 22; i >= 0; i--)
        if (!memcmp(buf + i, "PK\x05\x06", 4)) { eocd = i; break; }
    if (eocd < 0) rt_fatal("APK: no zip directory found");
    uint16_t count = *(uint16_t *)(buf + eocd + 10);
    uint32_t cd_size = *(uint32_t *)(buf + eocd + 12), cd_off = *(uint32_t *)(buf + eocd + 16);
    free(buf);
    uint8_t *cd = malloc(cd_size);
    fseek64(f, cd_off, SEEK_SET);
    fread(cd, 1, cd_size, f);
    entries = calloc(count, sizeof *entries);
    uint8_t *p = cd;
    for (int i = 0; i < count && p + 46 <= cd + cd_size; i++) {
        if (memcmp(p, "PK\x01\x02", 4)) break;
        uint16_t method = *(uint16_t *)(p + 10);
        uint32_t csize = *(uint32_t *)(p + 20);
        uint16_t nlen = *(uint16_t *)(p + 28), xlen = *(uint16_t *)(p + 30), clen = *(uint16_t *)(p + 32);
        uint32_t local = *(uint32_t *)(p + 42);
        ZipEntry *e = &entries[n_entries++];
        e->name = malloc(nlen + 1u);
        memcpy(e->name, p + 46, nlen);
        e->name[nlen] = 0;
        e->method = method;
        e->size = csize;
        e->offset = local;  /* local header; data offset resolved on read */
        p += 46 + nlen + xlen + clen;
    }
    free(cd);
    fclose(f);
    rt_log("APK: %d entries", n_entries);
}

/* Read a stored (uncompressed) entry. `path` may be a guest bundle path (".../bundle.apk/assets/x")
 * or a path inside the zip ("assets/x"). Returns malloc'd bytes or NULL. */
void *rt_apk_read(const char *path, size_t *len) {
    const char *inner = strstr(path, ".apk/");
    inner = inner ? inner + 5 : path;
    for (int i = 0; i < n_entries; i++) {
        ZipEntry *e = &entries[i];
        if (strcmp(e->name, inner)) continue;
        if (e->method != 0) { rt_log("APK: %s is compressed; not supported here", inner); return NULL; }
        SDL_LockMutex(apk_lock);
        FILE *f = open_apk();
        uint8_t hdr[30];
        fseek64(f, (int64_t)e->offset, SEEK_SET);
        fread(hdr, 1, 30, f);
        uint16_t nlen = *(uint16_t *)(hdr + 26), xlen = *(uint16_t *)(hdr + 28);
        void *data = malloc(e->size ? e->size : 1);
        fseek64(f, (int64_t)e->offset + 30 + nlen + xlen, SEEK_SET);
        size_t got = fread(data, 1, e->size, f);
        fclose(f);
        SDL_UnlockMutex(apk_lock);
        if (got != e->size) { free(data); return NULL; }
        *len = e->size;
        return data;
    }
    rt_log("APK: %s not found", inner);
    return NULL;
}
