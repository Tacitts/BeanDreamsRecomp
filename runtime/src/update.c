/* Updates from the project's GitHub releases, using the curl and tar programs that come with
 * Windows 10/11, macOS and Linux.
 *
 * Check: GET https://api.github.com/repos/<repo>/releases/latest and compare its tag with this build's
 * version. Update: download this platform's .zip asset, unpack it, and copy the program's files over
 * this install. game/ (the player's game, saves, backups), bdr_settings.ini, screenshots/ and logs are
 * never touched. Files in use (on Windows the exe and SDL3.dll) can't be overwritten, so they are
 * renamed to *.old first and removed on the next start. */
#include "rt.h"
#include "os.h"
#include "version.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>

#define UPDATE_REPO "Tacitts/BeanDreamsRecomp"

#if defined(_WIN32)
#define ASSET_TAG "windows-x64"
#define ASSET_EXT ".zip"
#elif defined(__APPLE__)
#define ASSET_TAG "macos"
#define ASSET_EXT ".zip"
#else
#define ASSET_TAG "linux-x64"
#define ASSET_EXT ".tar.gz"   /* GNU tar can't unpack zips */
#endif

static void set_err(char *err, size_t cap, const char *msg) { if (err) snprintf(err, cap, "%s", msg); }

/* curl and tar: Windows' own copies by full path (a different tar on PATH, e.g. Git's, handles
 * Windows paths differently); elsewhere the system ones. */
static const char *tool(const char *name, char *buf, size_t cap) {
#ifdef _WIN32
    const char *root = SDL_getenv("SystemRoot");
    snprintf(buf, cap, "%s\\System32\\%s.exe", root ? root : "C:\\Windows", name);
#else
    snprintf(buf, cap, "%s", name);
#endif
    return buf;
}

typedef struct { char *buf; size_t n, cap; } Text;

static void collect(void *ctx, const char *line) {
    Text *t = ctx;
    size_t l = strlen(line);
    if (t->n + l + 2 > t->cap) { t->cap = (t->n + l + 2) * 2; t->buf = realloc(t->buf, t->cap); }
    memcpy(t->buf + t->n, line, l);
    t->n += l;
    t->buf[t->n++] = '\n';
    t->buf[t->n] = 0;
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
    char url[512], curl[OS_PATH], ua[64];
    const char *env = SDL_getenv("BDR_UPDATE_API");   /* testing */
    if (env) snprintf(url, sizeof url, "%s", env);
    else snprintf(url, sizeof url, "https://api.github.com/repos/%s/releases/latest", UPDATE_REPO);
    snprintf(ua, sizeof ua, "BeanDreamsRecomp-updater/%s", BDR_VER_STRING);
    /* the HTTP status goes on a last line of its own */
    const char *argv[] = {tool("curl", curl, sizeof curl), "-sSL", "--max-time", "20", "-A", ua,
                          "-H", "Accept: application/vnd.github+json", "-w", "\n%{http_code}", url, NULL};
    Text t = {0};
    int rc = os_run(argv, NULL, collect, &t, NULL);
    int status = 0;
    if (t.buf) {
        size_t n = t.n;
        while (n && t.buf[n - 1] == '\n') n--;
        size_t ls = n;
        while (ls && t.buf[ls - 1] != '\n') ls--;
        status = atoi(t.buf + ls);
    }
    if (rc != 0 || !t.buf) { free(t.buf); return u->state = RT_UPDATE_ERROR; }
    if (status == 404) { free(t.buf); return u->state = RT_UPDATE_NO_RELEASES; }
    if (status != 200) { free(t.buf); return u->state = RT_UPDATE_ERROR; }
    json_str(t.buf, "tag_name", u->latest, sizeof u->latest);
    /* this platform's .zip asset (or, for older releases, the only zip) */
    char fallback[1024] = "";
    for (const char *p = t.buf; (p = strstr(p, "\"browser_download_url\"")); p++) {
        char link[1024];
        if (!json_str(p, "browser_download_url", link, sizeof link) || !strstr(link, ASSET_EXT)) continue;
        if (strstr(link, ASSET_TAG)) {
            snprintf(u->zip_url, sizeof u->zip_url, "%s", link);
            /* the asset's "size" comes earlier in the same object */
            for (const char *q = p; q > t.buf && *q != '{'; q--)
                if (!strncmp(q, "\"size\":", 7)) { u->zip_size = strtoll(q + 7, NULL, 10); break; }
            break;
        }
        if (!fallback[0]) snprintf(fallback, sizeof fallback, "%s", link);
    }
#ifdef _WIN32
    if (!u->zip_url[0] && fallback[0] && !strstr(fallback, "macos") && !strstr(fallback, "linux"))
        snprintf(u->zip_url, sizeof u->zip_url, "%s", fallback);
#endif
    free(t.buf);
    int a[3], b[3];
    parse_version(u->latest, a);
    parse_version(u->current, b);
    int newer = a[0] != b[0] ? a[0] > b[0] : a[1] != b[1] ? a[1] > b[1] : a[2] > b[2];
    return u->state = newer && u->zip_url[0] ? RT_UPDATE_AVAILABLE : RT_UPDATE_CURRENT;
}

/* ------------------------------------------------------------ applying */

static int is_kept(const char *rel) {
    static const char *keep[] = {"game", "bdr_settings.ini", "screenshots", "logs", "update"};
    for (unsigned i = 0; i < sizeof keep / sizeof *keep; i++) {
        size_t n = strlen(keep[i]);
        if (!SDL_strncasecmp(rel, keep[i], n) && (rel[n] == 0 || rel[n] == '/' || rel[n] == '\\')) return 1;
    }
    return 0;
}

typedef struct { const char *src, *dst, *rel; int files, ok; } CopyTree;

static int copy_cb(void *ctx, const char *name, int is_dir);

/* Copy every file under src/rel (the unpacked release) to dst/rel, recursively. */
static void copy_tree(const char *src, const char *dst, const char *rel, int *files, int *ok) {
    char dir[OS_PATH];
    if (*rel) os_join(dir, sizeof dir, src, rel, NULL);
    else snprintf(dir, sizeof dir, "%s", src);
    CopyTree c = {src, dst, rel, 0, 1};
    os_list_dir(dir, copy_cb, &c);
    *files += c.files;
    *ok &= c.ok;
}

static int copy_cb(void *ctx, const char *name, int is_dir) {
    CopyTree *c = ctx;
    char r[OS_PATH], from[OS_PATH], to[OS_PATH];
    if (*c->rel) os_join(r, sizeof r, c->rel, name, NULL);
    else snprintf(r, sizeof r, "%s", name);
    if (is_kept(r)) return 0;
    os_join(from, sizeof from, c->src, r, NULL);
    os_join(to, sizeof to, c->dst, r, NULL);
    if (is_dir) {
        os_mkdir(to);
        copy_tree(c->src, c->dst, r, &c->files, &c->ok);
        return 0;
    }
    if (os_exists(to) && !os_remove(to)) {   /* in use (this exe, its libraries): move it aside */
        char old[OS_PATH];
        snprintf(old, sizeof old, "%s.old", to);
        os_remove(old);
        os_rename(to, old);
    }
    if (os_rename(from, to) || os_copy_file(from, to)) c->files++;
    else { c->ok = 0; rt_log("update: could not write %s", to); }
    return 0;
}

int rt_update_apply_zip(const char *zip, char *err, size_t cap) {
    char upd[OS_PATH], work[OS_PATH], tar[OS_PATH];
    os_join(upd, sizeof upd, os_exe_dir(), "update", NULL);
    os_join(work, sizeof work, upd, "unpacked", NULL);
    os_remove_tree(work);
    os_mkdir(work);
    const char *argv[] = {tool("tar", tar, sizeof tar), "-xf", zip, "-C", work, NULL};
    int rc = os_run(argv, NULL, NULL, NULL, NULL);
    if (rc < 0) { set_err(err, cap, "The tar program is missing, so the update can't be unpacked."); return 0; }
    if (rc) { set_err(err, cap, "The downloaded update couldn't be unpacked."); return 0; }
    /* the zip holds one folder (BeanDreamsRecomp/) with the program in it */
    char src[OS_PATH], exe[OS_PATH];
#ifdef _WIN32
    const char *exe_name = "BeanDreamsRecomp.exe";
#else
    const char *exe_name = "BeanDreamsRecomp";
#endif
    os_join(src, sizeof src, work, "BeanDreamsRecomp", NULL);
    os_join(exe, sizeof exe, src, exe_name, NULL);
    if (!os_exists(exe)) {
        os_join(exe, sizeof exe, work, exe_name, NULL);
        if (!os_exists(exe)) { set_err(err, cap, "The downloaded update doesn't contain the program."); return 0; }
        snprintf(src, sizeof src, "%s", work);
    }
    int files = 0, ok = 1;
    copy_tree(src, os_exe_dir(), "", &files, &ok);
    rt_log("update: %d files replaced%s", files, ok ? "" : " (some failed)");
    os_remove_tree(work);
    if (!ok) set_err(err, cap, "Some files couldn't be replaced. Close other copies of the game and try again.");
    return ok;
}

/* progress while curl downloads: the file's size so far against the expected size */
typedef struct { const char *path; int64_t total; void (*progress)(int, void *); void *ctx; volatile int done; } Watch;

static int SDLCALL watch_thread(void *arg) {
    Watch *w = arg;
    while (!w->done) {
        int64_t n = os_file_size(w->path);
        if (w->total > 0 && n > 0 && w->progress) w->progress((int)(n * 100 / w->total), w->ctx);
        SDL_Delay(200);
    }
    return 0;
}

int rt_update_download_and_apply(const RtUpdate *u, void (*progress)(int pct, void *ctx), void *ctx, char *err, size_t cap) {
#ifdef __APPLE__
    /* an .app can't safely replace itself (macOS may run it from a read-only copy): open the release page,
     * where the player downloads the new app. The player's files are in Application Support and stay. */
    (void)progress; (void)ctx;
    char page[256];
    snprintf(page, sizeof page, "https://github.com/%s/releases/tag/%s", UPDATE_REPO, u->latest);
    SDL_OpenURL(page);
    set_err(err, cap, "The download page opened in your browser. Replace the app with the new one; your game, "
                      "saves and settings are kept.");
    return 0;
#endif
    char dir[OS_PATH], zip[OS_PATH], curl[OS_PATH];
    os_join(dir, sizeof dir, os_exe_dir(), "update", NULL);
    os_mkdir(dir);
    os_join(zip, sizeof zip, dir, "download" ASSET_EXT, NULL);
    os_remove(zip);
    Watch w = {zip, u->zip_size, progress, ctx, 0};
    SDL_Thread *th = SDL_CreateThread(watch_thread, "update-progress", &w);
    const char *argv[] = {tool("curl", curl, sizeof curl), "-sSfL", "--retry", "2", "-o", zip, u->zip_url, NULL};
    int rc = os_run(argv, NULL, NULL, NULL, NULL);
    w.done = 1;
    if (th) SDL_WaitThread(th, NULL);
    if (rc != 0) {
        set_err(err, cap, rc < 0 ? "The curl program is missing, so the update can't be downloaded."
                                  : "The download failed. Check your connection and try again.");
        os_remove(zip);
        return 0;
    }
    if (progress) progress(100, ctx);
    int ok = rt_update_apply_zip(zip, err, cap);
    os_remove(zip);
    os_remove(dir);
    return ok;
}

/* At start-up: remove files left aside by an update (they were in use then) and its leftovers. */
static int old_cb(void *ctx, const char *name, int is_dir) {
    size_t n = strlen(name);
    if (!is_dir && n > 4 && !strcmp(name + n - 4, ".old")) {
        char p[OS_PATH];
        os_join(p, sizeof p, (const char *)ctx, name, NULL);
        os_remove(p);
    }
    return 0;
}

void rt_update_cleanup(void) {
    char p[OS_PATH];
    os_join(p, sizeof p, os_exe_dir(), "update", NULL);
    os_remove_tree(p);
    const char *subdirs[] = {"", "sdk", "python", "toolchain"};
    for (unsigned i = 0; i < sizeof subdirs / sizeof *subdirs; i++) {
        if (*subdirs[i]) os_join(p, sizeof p, os_exe_dir(), subdirs[i], NULL);
        else snprintf(p, sizeof p, "%s", os_exe_dir());
        os_list_dir(p, old_cb, p);
    }
}
