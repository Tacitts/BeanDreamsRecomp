/* Game installation and installed-layout checks (extracted from the old launcher.c).
 *
 * Folder layout next to the executable (or in os_data_dir() on macOS):
 *   game/        installed game (bean-dreams.apk, libKumoGame.so, the compiled game library, install.json,
 *                save/, save-backups/, achievements.txt, levels.tsv, icon.png, cache/)
 *   sdk/         runtime import library + header for compiling the game
 *   toolchain/   bundled compiler (Windows)          (or env BDR_TOOLCHAIN)
 *   python/      bundled embeddable Python (Windows) (or env BDR_PYTHON)
 *   translator/  recomp + tools scripts               (or env BDR_TRANSLATOR = repository root)
 */
#include "rt.h"
#include "os.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>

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

/* a bundled tool next to the exe, or the environment variable's folder + suffix, or `fallback` */
static void tool_path(char *out, const char *bundled_rel, const char *env, const char *env_suffix, const char *fallback) {
    os_join(out, OS_PATH, os_exe_dir(), bundled_rel, NULL);
    if (os_exists(out)) return;
    const char *e = SDL_getenv(env);
    if (e) { snprintf(out, OS_PATH, "%s%s", e, env_suffix); return; }
    snprintf(out, OS_PATH, "%s", fallback);
}

typedef struct {
    FILE *log;
    int cli;
    void (*progress)(int pct, const char *msg, void *ctx);
    void *ctx;
    char *err;
    size_t err_cap;
} ScriptCtx;

static void script_line(void *vctx, const char *line) {
    ScriptCtx *c = vctx;
    if (c->log) { fprintf(c->log, "%s\n", line); fflush(c->log); }
    if (!strncmp(line, "@@error ", 8)) {
        if (c->err && c->err_cap) snprintf(c->err, c->err_cap, "%s", line + 8);
    } else if (!strncmp(line, "@@ ", 3)) {
        char *msg = NULL;
        int pct = (int)strtol(line + 3, &msg, 10);
        msg = msg && *msg ? msg + 1 : "";
        if (c->cli) { printf("%3d%% %s\n", pct, msg); fflush(stdout); }
        else if (c->progress) c->progress(pct, msg, c->ctx);
    }
}

static int run_script(const char *script, const char *const *args, const char *log_name, int cli,
                      void (*progress)(int pct, const char *msg, void *ctx), void *ctx,
                      char *err, size_t err_cap) {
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
    argv[n++] = python; argv[n++] = "-I"; argv[n++] = "-B"; argv[n++] = "-u"; argv[n++] = path;
    for (int i = 0; args[i] && n < 31; i++) argv[n++] = args[i];
    argv[n] = NULL;
    ScriptCtx c = {os_fopen(game_path(logpath, log_name), "w"), cli, progress, ctx, err, err_cap};
    if (c.log) { for (int i = 0; i < n; i++) fprintf(c.log, "%s%s", i ? " " : "", argv[i]); fprintf(c.log, "\n"); }
    if (err && err_cap) err[0] = 0;
    int code = os_run(argv, os_exe_dir(), script_line, &c, NULL);
    if (err && err_cap) {
#ifdef _WIN32
        if (code < 0) snprintf(err, err_cap, "Could not start %s.", python);
#elif defined(__APPLE__)
        if (code < 0)
            snprintf(err, err_cap, "Python 3 was not found. Install Apple's Command Line Tools (run "
                                   "xcode-select --install in Terminal), then try again.");
#else
        if (code < 0)
            snprintf(err, err_cap, "Python 3 was not found. Install python3 and clang with your package "
                                   "manager (for example: sudo apt install python3 clang).");
#endif
        else if (code && !err[0])
            snprintf(err, err_cap, "The script stopped with an error (see game" OS_SEP "%s).", log_name);
    }
    if (c.log) fclose(c.log);
    return code ? (code < 0 ? 1 : code) : 0;
}

int rt_install_apk(const char *apk, void (*progress)(int pct, const char *msg, void *ctx), void *ctx,
                   char *err, size_t err_cap) {
    char toolchain[OS_PATH], sdk[OS_PATH];
    tool_path(toolchain, "toolchain", "BDR_TOOLCHAIN", "", "");
    os_join(sdk, sizeof sdk, os_exe_dir(), "sdk", NULL);
    const char *args[] = {apk, "--game", os_game_dir(), "--toolchain", toolchain, "--sdk", sdk, NULL};
    return run_script("install_game.py", args, "install.log", 0, progress, ctx, err, err_cap);
}

int rt_install_cli(const char *apk) {
    char toolchain[OS_PATH], sdk[OS_PATH], err[512] = "";
    tool_path(toolchain, "toolchain", "BDR_TOOLCHAIN", "", "");
    os_join(sdk, sizeof sdk, os_exe_dir(), "sdk", NULL);
    const char *args[] = {apk, "--game", os_game_dir(), "--toolchain", toolchain, "--sdk", sdk, NULL};
    int code = run_script("install_game.py", args, "install.log", 1, NULL, NULL, err, sizeof err);
    if (code) printf("install failed: %s\n", err);
    return code;
}
