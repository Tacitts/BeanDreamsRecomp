/* Bean Dreams Recomp runtime: internal declarations. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include "bdr_cpu.h"

#ifdef __cplusplus
extern "C" {
#define BDR_NORETURN __attribute__((noreturn))
#else
#define BDR_NORETURN _Noreturn
#endif

/* ---- logging ---- */
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
BDR_NORETURN void rt_fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern int rt_verbose;
extern int rt_interactive;
void rt_install_crash_handler(void);

/* ---- image / loader ---- */
typedef struct {
    uint64_t base;          /* host address of guest address 0 */
    uint64_t size;
    uint64_t init_array, init_count;
    uint64_t fini_array, fini_count;
} RtImage;
extern RtImage rt_img;
void rt_load_image(const char *so_path);
uint64_t rt_symbol(const char *name);         /* exported symbol -> host address (0 if missing) */
const char *rt_symbol_name(uint64_t addr);   /* nearest symbol name for diagnostics */

/* ---- functions and thunks ----
 * Guest code holds plain addresses. Translated functions are found by address in
 * bdr_function_table; host functions callable from guest code (imports, JNI) get a fake
 * address in the thunk region. */
typedef struct { uint64_t addr; bdr_fn fn; } bdr_entry;
extern unsigned bdr_function_count;            /* set by rt_load_game_dll() */
extern const bdr_entry *bdr_function_table;
void rt_load_game_dll(const char *dll_path_utf8);

typedef struct { const char *name; bdr_fn fn; } rt_import;
extern const rt_import rt_imports[];
extern const unsigned rt_import_count;

uint64_t rt_thunk(bdr_fn fn, const char *name);  /* register a host function, get its guest address */
uint64_t rt_import_addr(const char *name);       /* guest address of an import (0 if unknown) */
bdr_fn rt_lookup(uint64_t addr);                 /* translated function or thunk at addr */

/* ---- guest threads ---- */
typedef struct RtThread {
    CPU cpu;
    uint8_t *stack;
    size_t stack_size;
    uint64_t *tls;          /* bionic TLS slots; tpidr points here */
    int guest_errno;
    void *dlerror;
} RtThread;

RtThread *rt_thread_current(void);      /* creates the context for the calling host thread on first use */
static inline CPU *rt_cpu(void) { return &rt_thread_current()->cpu; }

/* Call a guest function with up to 8 integer args; returns x0. Saves/restores nothing: the caller
 * is either host code with no guest state, or an import shim (callers expect clobbers). */
uint64_t rt_call(uint64_t fn, int n, ...);
/* Same, but on a given CPU and with float args already placed by the caller. */
void rt_call_cpu(CPU *c, uint64_t fn);

/* Guest variadic / va_list argument readers (AAPCS64). */
typedef struct {
    CPU *c;
    int gr, vr;             /* next register index (gr: x0..x7, vr: v0..v7) */
    uint64_t stack;         /* next stack slot */
    uint64_t va;            /* non-zero: reading from a guest va_list at this address */
} RtArgs;
void rt_args_regs(RtArgs *a, CPU *c, int first_gr, int first_vr);
void rt_args_valist(RtArgs *a, CPU *c, uint64_t va_list_addr);
uint64_t rt_arg_int(RtArgs *a);
double rt_arg_double(RtArgs *a);

/* printf / scanf engines over guest arguments. */
int rt_vformat(char *out, size_t cap, const char *fmt, RtArgs *a);  /* like vsnprintf */
int rt_vscan(const char *in, const char *fmt, RtArgs *a);           /* like vsscanf */

/* errno */
void rt_set_errno(int e);
int *rt_errno_ptr(void);

/* helpers for import shims */
#define ARG(i) (c->x[i])
#define FARG(i) (c->v[i].f[0])
#define DARG(i) (c->v[i].fd[0])
#define RET(val) do { c->x[0] = (uint64_t)(val); } while (0)
#define RETF(val) do { V128 _t = {0}; _t.f[0] = (val); c->v[0] = _t; } while (0)
#define RETD(val) do { V128 _t = {0}; _t.fd[0] = (val); c->v[0] = _t; } while (0)
#define IMPORT(name) void imp_##name(CPU *c)
#define PTR(x) ((void *)(uintptr_t)(x))

/* JNI */
void rt_jni_init(void);
uint64_t rt_jni_env(void);       /* guest JNIEnv* for the current thread */
uint64_t rt_jni_vm(void);
uint64_t rt_jni_new_string(const char *utf8);
uint64_t rt_jni_responder(void);

/* settings (settings.c, bdr_settings.ini next to the executable) */
enum { ACT_LEFT, ACT_RIGHT, ACT_TAP, ACT_BACK, ACT_ZOOM, ACT_ACHIEVEMENTS, ACT_FULLSCREEN, ACT_SCREENSHOT, ACT_TIMER,
       ACT_RESTART, ACT_COUNT };
typedef struct { const char *id, *label, *key1, *key2, *pad; } RtActionInfo;   /* SDL key / gamepad button names */
extern const RtActionInfo rt_actions[ACT_COUNT];
typedef struct {
    int width, height, fullscreen, fullscreen_exclusive, vsync, max_fps, msaa, render_scale, pixel_filter;
    int has_win_pos, win_x, win_y;
    char renderer[16];                       /* "auto", "native" or "angle" */
    int volume;                              /* 0..100 */
    int rumble, hide_cursor;
    char key1[ACT_COUNT][32], key2[ACT_COUNT][32], pad[ACT_COUNT][32];
    int timer, backups, toasts;
    int skip_launcher;
    char discord_id[32];
} RtSettings;
void rt_settings_path(const char *ini);
void rt_settings_get_string(const char *sec, const char *key, const char *def, char *out, size_t cap);
int rt_settings_get_int(const char *sec, const char *key, int def);
void rt_settings_set_string(const char *sec, const char *key, const char *value);   /* NULL removes */
void rt_settings_set_int(const char *sec, const char *key, int v);
RtSettings rt_settings_load(void);
void rt_settings_save(const RtSettings *s);
void rt_settings_save_window(int x, int y);
void rt_settings_save_timer(int on);
const char *rt_settings_renderer(void);

/* launcher / installed layout (launcher.c) */
/* paths are UTF-8 (os.h); rt_exe_dir()/rt_game_dir() are os_exe_dir()/os_game_dir() */
#define rt_exe_dir os_exe_dir
#define rt_game_dir os_game_dir
const char *os_exe_dir(void);
const char *os_game_dir(void);
int rt_game_installed(void);
int rt_game_needs_rebuild(void);        /* installed with an older translator */
int rt_install_cli(const char *apk);  /* installer without the window; returns exit code */
int rt_install_apk(const char *apk, void (*progress)(int pct, const char *msg, void *ctx), void *ctx,
                   char *err, size_t err_cap);
void rt_log_set_path(const char *path);
#define BDR_TRANSLATOR_VERSION 6         /* must match tools/install_game.py */

/* images (image.c): 32-bit BGRA, straight alpha, rows top-down */
typedef struct { int w, h; uint8_t *px; } RtImage32;
RtImage32 *rt_image_new(int w, int h);
void rt_image_free(RtImage32 *img);
RtImage32 *rt_image_load(const char *path);
RtImage32 *rt_image_load_mem(const void *data, size_t len);
int rt_image_save_png(const char *path, int w, int h, const uint8_t *bgra);
RtImage32 *rt_image_resample(const RtImage32 *src, float sx, float sy, float sw, float sh, int w, int h);
struct SDL_Surface *rt_image_surface(const RtImage32 *img);   /* a copy as an SDL surface */
int rt_game_icon_extract(void);          /* game/icon.png from the installed APK */
RtImage32 *rt_game_icon(void);
int rt_make_shortcut(const char *folder);   /* NULL = desktop; "Bean Dreams.lnk" with the game's icon */
const char *rt_features_level_name(void);      /* "category - name" of the current level */
int rt_features_level_complete(void);   /* a level's summary screen is up */
int rt_features_map_zoomed_out(void);           /* on the world map, zoomed out to the overview */
typedef struct { const char *id, *title, *description; } RtAchievement;
const RtAchievement *rt_achievements(int *count);   /* the game's 31 achievements, store order */
const char *rt_achievement_title(const char *id);   /* "bq2_wallclimber" -> "Wallclimber" */
/* the icon for an achievement (game/achievement-icons, else the shipped achievement-icons), matched on the
 * achievement's name or ID ignoring case and punctuation; NULL / 0 when there's none */
int rt_achievement_icon_path(const char *id, char *out, size_t cap);
RtImage32 *rt_achievement_icon(const char *id);
void rt_overlay_read_fb(unsigned fb, int w, int h, void *out);
void rt_overlay_bind_fb(unsigned fb);

/* updates from GitHub releases (update.c) */
enum { RT_UPDATE_UNKNOWN, RT_UPDATE_ERROR, RT_UPDATE_NO_RELEASES, RT_UPDATE_CURRENT, RT_UPDATE_AVAILABLE };
typedef struct { int state; char current[32], latest[64], zip_url[1024]; int64_t zip_size; } RtUpdate;
int rt_update_check(RtUpdate *u);                               /* returns u->state */
int rt_update_download_and_apply(const RtUpdate *u, void (*progress)(int pct, void *ctx), void *ctx, char *err, size_t cap);
int rt_update_apply_zip(const char *zip, char *err, size_t cap);
void rt_update_cleanup(void);                                   /* remove *.old left by an update */

/* text (text.c): the embedded Inter font via stb_truetype; strings are UTF-8 */
typedef struct RtFont RtFont;
enum { RT_FONT_REGULAR, RT_FONT_SEMIBOLD, RT_FONT_BOLD };
RtFont *rt_font_get(int weight, float px);     /* px = em size, like a point size in pixels */
float rt_font_ascent(const RtFont *f);
float rt_font_line_height(const RtFont *f);
float rt_font_text_width(RtFont *f, const char *s, int len);   /* len -1: to the end */
void rt_font_draw(RtFont *f, const char *s, int len, uint32_t *buf, int bw, int bh, float x, float baseline,
                  uint32_t rgb, float alpha, int cx0, int cy0, int cx1, int cy1);
const uint8_t *rt_font_glyph(RtFont *f, uint32_t cp, int *w, int *h, int *xoff, int *yoff, float *advance);
uint32_t rt_utf8_next(const char **s);

/* saves (saves.c) */
void rt_saves_backup(int keep);          /* copy game\save to game\save-backups\<time> */
int rt_saves_list(char names[][64], int max);
int rt_saves_restore(const char *name);

/* extras (features.c) */
void rt_features_init(const RtSettings *s, int win_w, int win_h);
void rt_features_update_settings(const RtSettings *s);
void rt_features_frame(int win_w, int win_h, float dt);    /* draws timer / toasts after the game frame */
void rt_features_toast(const char *text);
int rt_pad_is_playstation(int sdl_gamepad_type);
void rt_features_toggle_timer(void);
void rt_features_step(float dt);                /* one game logic step happened */
void rt_features_screenshot(int w, int h);
void rt_features_shutdown(void);
enum { RT_MENU_CLOSE, RT_MENU_UP, RT_MENU_DOWN, RT_MENU_PAGE_UP, RT_MENU_PAGE_DOWN };
void rt_features_test_toast(int i);              /* tests: an achievement pop-up */
void rt_features_achievements_open(void);       /* the in-game achievements menu */
int rt_features_menu_open(void);
void rt_features_menu_input(int cmd);
int rt_features_menu_inside(float x, float y);  /* window pixels */
void rt_discord_init(const char *client_id);
void rt_discord_update(const char *details, const char *state);
void rt_discord_shutdown(void);

/* Java callbacks: jni.c hands every call to the platform layer first */
typedef union { uint64_t j; double d; float f; } RtJVal;
int rt_java_dispatch(const char *method, const char *sig, const RtJVal *args, RtJVal *ret);  /* 1 = handled */
const char *rt_jni_string(uint64_t handle);
int rt_jni_array_len(uint64_t handle);               /* Java object arrays (String[] and so on) */
uint64_t rt_jni_array_get(uint64_t handle, int i);
void rt_platform_frame(uint64_t (*entry_of)(const char *));
extern int rt_quit_requested;
extern int rt_skip_videos;

/* APK contents (stored entries) */
void rt_apk_init(const char *host_apk_utf8);
void *rt_apk_read(const char *path, size_t *len);

/* audio */
void rt_audio_init(void);
void rt_audio_load_sound(const char *name, const char *path);
void rt_audio_unload_sound(const char *name);
int64_t rt_audio_play_sound(const char *name, float volume, float pitch, int loop);
void rt_audio_stop_sound(int64_t id);
void rt_audio_set_volume(int64_t id, float v);
void rt_audio_set_pitch(int64_t id, float p);
int rt_audio_playing(int64_t id);
float rt_audio_get_volume(int64_t id);
float rt_audio_get_pitch(int64_t id);
void rt_audio_play_music(const char *path, int loop);
void rt_audio_stop_music(void);
void rt_audio_music_volume(float v);
void rt_audio_music_enabled(int on);
float rt_audio_music_time(void);
void rt_audio_master_volume(float v);
void rt_audio_set_sound_listener(void (*fn)(const char *name));   /* called for every playSound */
void rt_mf_init(void);

/* overlay renderer (overlay.c): draws with its own GL objects, restoring the game's GL state */
void rt_overlay_init(void *(*load)(const char *));
int rt_overlay_ready(void);
void rt_overlay_begin(int w, int h);
void rt_overlay_end(void);
void rt_overlay_clear(float r, float g, float b);
void rt_overlay_quad(unsigned tex, float x, float y, float w, float h, float u0, float v0, float u1, float v1,
                     float r, float g, float b, float a);
void rt_overlay_rect(float x, float y, float w, float h, float r, float g, float b, float a);
void rt_overlay_text(const char *s, float x, float y, float scale, float r, float g, float b, float a);
float rt_overlay_text_width(const char *s, float scale);
unsigned rt_overlay_texture(int w, int h, const void *rgba, int nearest);
void rt_overlay_texture_update(unsigned tex, int w, int h, const void *rgba);
void rt_overlay_texture_free(unsigned tex);
void rt_overlay_texture_filter(unsigned tex, int nearest);
int rt_overlay_target(int w, int h, unsigned *fb, unsigned *tex, unsigned *rb);
void rt_overlay_target_free(unsigned fb, unsigned tex, unsigned rb);
void rt_overlay_read_pixels(int w, int h, void *out);

/* video (video.c) */
void rt_video_play(const char *path);
int rt_video_playing(void);
void rt_video_frame(int win_w, int win_h);
void rt_video_stop(void);

/* stdio / filesystem */
void rt_stdio_init(void);
void rt_fs_init(const char *apk_host, const char *save_host);  /* UTF-8 host paths */

#ifdef __cplusplus
}
#endif
