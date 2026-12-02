/* Save backups: game/save is copied to game/save-backups/YYYY-MM-DD HH.MM.SS when the game starts
 * (if it changed since the newest backup); the newest `keep` backups are kept. */
#include "rt.h"
#include "os.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const char *from, *to; int n; } CopyCtx;

static int copy_cb(void *ctx, const char *name, int is_dir) {
    CopyCtx *c = ctx;
    if (is_dir || name[0] == '.') return 0;   /* skip .signature */
    char a[OS_PATH], b[OS_PATH];
    os_join(a, sizeof a, c->from, name, NULL);
    os_join(b, sizeof b, c->to, name, NULL);
    if (os_copy_file(a, b)) c->n++;
    return 0;
}

static int copy_dir(const char *from, const char *to) {
    if (!os_is_dir(from)) return 0;
    os_mkdir(to);
    CopyCtx c = {from, to, 0};
    os_list_dir(from, copy_cb, &c);
    return c.n;
}

typedef struct { const char *dir; uint64_t sig; } SigCtx;

static int sig_cb(void *ctx, const char *name, int is_dir) {
    SigCtx *c = ctx;
    if (is_dir) return 0;
    char p[OS_PATH];
    os_join(p, sizeof p, c->dir, name, NULL);
    uint64_t v = (uint64_t)os_file_size(p) ^ (uint64_t)os_file_mtime(p);
    c->sig = (c->sig ^ v) * 1099511628211ull;
    return 0;
}

/* Combined size + last write time of the files in a folder: a cheap "did it change" check. */
static uint64_t dir_signature(const char *dir) {
    if (!os_is_dir(dir)) return 0;
    SigCtx c = {dir, 1469598103934665603ull};
    os_list_dir(dir, sig_cb, &c);
    return c.sig == 1469598103934665603ull ? 0 : c.sig;
}

typedef struct { char (*names)[64]; int n, max; } ListCtx;

static int list_cb(void *ctx, const char *name, int is_dir) {
    ListCtx *c = ctx;
    if (is_dir && name[0] != '.' && c->n < c->max) snprintf(c->names[c->n++], 64, "%s", name);
    return 0;
}

static int cmp_desc(const void *a, const void *b) { return -strcmp((const char *)a, (const char *)b); }

int rt_saves_list(char names[][64], int max) {
    char root[OS_PATH];
    os_join(root, sizeof root, os_game_dir(), "save-backups", NULL);
    ListCtx c = {names, 0, max};
    os_list_dir(root, list_cb, &c);
    qsort(names, (size_t)c.n, sizeof names[0], cmp_desc);
    return c.n;
}

void rt_saves_backup(int keep) {
    char save[OS_PATH], root[OS_PATH], dst[OS_PATH], stamp[64];
    os_join(save, sizeof save, os_game_dir(), "save", NULL);
    os_join(root, sizeof root, os_game_dir(), "save-backups", NULL);
    uint64_t sig = dir_signature(save);
    if (!sig) return;   /* nothing saved yet */
    os_mkdir(root);
    static char names[256][64];
    int n = rt_saves_list(names, 256);
    if (n && keep) {   /* skip when unchanged since the newest backup (keep = 0: forced) */
        char newest[OS_PATH];
        os_join(newest, sizeof newest, root, names[0], ".signature", NULL);
        FILE *f = os_fopen(newest, "rb");
        uint64_t old = 0;
        if (f) { if (fread(&old, sizeof old, 1, f) != 1) old = 0; fclose(f); }
        if (old == sig) return;
    }
    int y, mo, d, h, mi, s;
    os_local_time(&y, &mo, &d, &h, &mi, &s, NULL);
    snprintf(stamp, sizeof stamp, "%04d-%02d-%02d %02d.%02d.%02d", y, mo, d, h, mi, s);
    os_join(dst, sizeof dst, root, stamp, NULL);
    if (copy_dir(save, dst)) {
        char sigf[OS_PATH];
        os_join(sigf, sizeof sigf, dst, ".signature", NULL);
        os_write_file(sigf, &sig, sizeof sig);
        rt_log("saves: backed up to %s", dst);
    }
    if (keep > 0) {
        n = rt_saves_list(names, 256);
        for (int i = keep; i < n; i++) {
            char old[OS_PATH];
            os_join(old, sizeof old, root, names[i], NULL);
            os_remove_tree(old);
        }
    }
}

int rt_saves_restore(const char *name) {
    char save[OS_PATH], src[OS_PATH];
    os_join(save, sizeof save, os_game_dir(), "save", NULL);
    os_join(src, sizeof src, os_game_dir(), "save-backups", name, NULL);
    if (!os_is_dir(src)) return 0;
    rt_saves_backup(0);
    os_remove_tree(save);
    return copy_dir(src, save) > 0;
}
