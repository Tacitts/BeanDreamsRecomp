/* Bean Dreams Recomp: launcher entry point and the game loop.
 *
 *   BeanDreamsRecomp                    launcher window
 *   BeanDreamsRecomp --play             installed game (game\ next to the executable), saved settings
 *   BeanDreamsRecomp --install APK      the launcher's installer without a window
 *   BeanDreamsRecomp --dll D --so S --apk A [--save DIR]   explicit files (development)
 * Test options: --size WxH --headless --frames N --screenshot F --tap FRAME:X,Y[:HELD] --novsync
 *               --renderer auto|native|angle --scale PERCENT -v
 *
 * The game is driven through its Java entry points: NativeInit, NativeResized, NativeActivate,
 * NativeRender every frame, pointer events for touches and NativeKeyDownUp for Back. */
#include "rt.h"
#include "settings_overlay.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "os.h"
#include <SDL3/SDL.h>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

typedef void *(*rt_gl_loader)(const char *name);
int rt_gl_load(rt_gl_loader load);
extern unsigned rt_gl_default_fb;
extern SDL_Gamepad *rt_active_pad;

static uint64_t entry(const char *name) {
    char full[256];
    snprintf(full, sizeof full, "Java_com_kumobius_android_NativeInterface_%s", name);
    uint64_t a = rt_symbol(full);
    if (!a) rt_fatal("entry point %s not found", full);
    return a;
}

/* absolute form of a path (relative to the current folder) */
static int full_path(const char *in, char *out, size_t cap) {
#ifdef _WIN32
    wchar_t wi[OS_PATH], wo[OS_PATH];
    MultiByteToWideChar(CP_UTF8, 0, in, -1, wi, OS_PATH);
    if (!GetFullPathNameW(wi, OS_PATH, wo, NULL)) return 0;
    return WideCharToMultiByte(CP_UTF8, 0, wo, -1, out, (int)cap, NULL, NULL) > 0;
#else
    if (in[0] == '/') { snprintf(out, cap, "%s", in); return 1; }
    char *cwd = SDL_GetCurrentDirectory();
    if (!cwd) return 0;
    snprintf(out, cap, "%s%s", cwd, in);   /* SDL's current directory ends with a separator */
    SDL_free(cwd);
    return 1;
#endif
}

static void to_slashes(char *s) { for (; *s; s++) if (*s == '\\') *s = '/'; }

static uint64_t env, resp;
static const uint64_t clazz = 0;  /* static native methods receive the class; the game ignores it */

static void call_entry(const char *name, int n, uint64_t a3, uint64_t a4) {
    rt_call(entry(name), n, env, clazz, resp, a3, a4);
}

/* NativePointer{Down,Move,Up,Cancel}(env, clazz, responder, int id, float x, float y, float pressure) */
static void pointer_event(const char *name, int id, float x, float y) {
    CPU *c = rt_cpu();
    V128 v = {0};
    v.f[0] = x; c->v[0] = v;
    v.f[0] = y; c->v[1] = v;
    v.f[0] = 1.0f; c->v[2] = v;
    c->x[0] = env; c->x[1] = clazz; c->x[2] = resp; c->x[3] = (uint64_t)id;
    rt_call_cpu(c, entry(name));
}

/* NativeKeyDownUp(env, clazz, responder, int keycode, int down) */
static void key_event(int keycode, int down) {
    rt_call(entry("NativeKeyDownUp"), 5, env, clazz, resp, (uint64_t)keycode, (uint64_t)down);
}

/* The game has its own controller support (built for Android TV / OUYA): menus get a focus highlight and
 * d-pad navigation while NativeRender says a d-pad is present. It is on after keyboard or controller
 * input and off after the mouse is used. */
static int dpad_mode;

static void render(float dt) {
    CPU *c = rt_cpu();
    V128 t = {0};
    t.f[0] = dt;
    c->v[0] = t;
    c->x[0] = env; c->x[1] = clazz; c->x[2] = resp; c->x[3] = (uint64_t)dpad_mode;
    /* With an offscreen target (render scale, pillarbox) the game must start each frame drawing into it:
     * screens without effects never bind a framebuffer themselves, so the redirect alone misses them. */
    if (rt_gl_default_fb) rt_overlay_bind_fb(rt_gl_default_fb);
    rt_call_cpu(c, entry("NativeRender"));
    rt_features_step(dt);
}

/* Save the current back buffer as a BMP (tests). */
static void screenshot_bmp(const char *path, int w, int h) {
    uint8_t *px = malloc((size_t)w * h * 4);
    rt_overlay_read_pixels(w, h, px);
    SDL_Surface *s = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_ABGR8888);
    for (int y = 0; y < h; y++)  /* GL rows are bottom-up */
        memcpy((uint8_t *)s->pixels + (size_t)y * s->pitch, px + (size_t)(h - 1 - y) * w * 4, (size_t)w * 4);
    if (!SDL_SaveBMP(s, path)) rt_log("screenshot failed: %s", SDL_GetError());
    else rt_log("screenshot saved to %s", path);
    SDL_DestroySurface(s);
    free(px);
}

/* ------------------------------------------------------------ window, render target */

static SDL_Window *win;
static int win_w, win_h;          /* window size in pixels */
static int game_w, game_h;        /* size the game renders at (render scale) */
static int scale_pct = 100, pixel_filter;
static unsigned target_fb, target_tex, target_rb;

/* Where the game's image goes in the window. Wider than MAX_ASPECT (21:9 plus a little) the game's
 * backgrounds no longer cover the screen, so the image is pillarboxed. */
#define MAX_ASPECT 2.4f
static int view_x, view_w;
static int force_target;          /* --grab-title: always render into the offscreen target */

static void update_render_target(void) {
    view_w = win_w;
    if ((float)win_w / (float)(win_h ? win_h : 1) > MAX_ASPECT) view_w = (int)(win_h * MAX_ASPECT);
    view_x = (win_w - view_w) / 2;
    game_w = view_w * scale_pct / 100;
    game_h = win_h * scale_pct / 100;
    if (game_w < 1) game_w = 1;
    if (game_h < 1) game_h = 1;
    if (target_fb) { rt_overlay_target_free(target_fb, target_tex, target_rb); target_fb = target_tex = target_rb = 0; }
    rt_gl_default_fb = 0;
    if ((scale_pct != 100 || view_w != win_w || force_target) && rt_overlay_ready()) {
        if (rt_overlay_target(game_w, game_h, &target_fb, &target_tex, &target_rb)) {
            rt_overlay_texture_filter(target_tex, pixel_filter);
            rt_gl_default_fb = target_fb;
        } else {
            game_w = win_w; game_h = win_h; view_x = 0; view_w = win_w;
        }
    }
}

static void present_render_target(void) {
    if (!target_fb) return;
    rt_overlay_begin(win_w, win_h);
    if (view_w != win_w) rt_overlay_clear(0, 0, 0);
    rt_overlay_quad(target_tex, (float)view_x, 0, (float)view_w, (float)win_h, 0, 1, 1, 0, 1, 1, 1, 1);   /* FBO rows are bottom-up */
    rt_overlay_end();
}

/* ------------------------------------------------------------ input: bindings -> actions */

static RtSettings S;
static SDL_Keycode bind_key[ACT_COUNT][2];
static SDL_GamepadButton bind_pad[ACT_COUNT];
/* left stick direction (-1 / 0 / 1 on each axis) per controller, so an idle second controller's
 * resting stick can't cancel the one in use */
static struct { SDL_JoystickID id; int xy[2]; } sticks[8];
static int *stick_of(SDL_JoystickID id) {
    for (int i = 0; i < 8; i++) if (sticks[i].id == id) return sticks[i].xy;
    for (int i = 0; i < 8; i++) if (!sticks[i].id) { sticks[i].id = id; return sticks[i].xy; }
    return sticks[0].xy;
}
static int want_fullscreen_toggle, want_screenshot;

/* Android key codes the game understands (ZEngine::AndroidTranslateKey): its menus and the bean's
 * steering read these as Left/Right/Up/Down, Accept, Cancel, Menu and "button 2". */
enum {
    AK_BACK = 4, AK_UP = 19, AK_DOWN = 20, AK_LEFT = 21, AK_RIGHT = 22, AK_CENTER = 23,
    AK_A = 96, AK_B = 97, AK_X = 99, AK_Y = 100, AK_L1 = 102, AK_R1 = 103, AK_THUMBL = 106, AK_THUMBR = 107,
    AK_START = 108,
};

/* Several inputs can hold the same game key (d-pad and stick, two keyboard keys): send a key down when
 * the first one presses it and a key up when the last one lets go. */
static int key_holds[256];
static void game_key(int code, int down) {
    if (code <= 0 || code > 255) return;
    if (down) { if (key_holds[code]++ == 0) key_event(code, 1); }
    else if (key_holds[code] > 0 && --key_holds[code] == 0) key_event(code, 0);
}

static int pad_key(SDL_GamepadButton b) {
    switch (b) {
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return AK_UP;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return AK_DOWN;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return AK_LEFT;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return AK_RIGHT;
    case SDL_GAMEPAD_BUTTON_SOUTH: return AK_A;           /* accept */
    case SDL_GAMEPAD_BUTTON_EAST: return AK_B;            /* cancel / back */
    case SDL_GAMEPAD_BUTTON_WEST: return AK_X;
    case SDL_GAMEPAD_BUTTON_NORTH: return AK_Y;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return AK_L1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return AK_R1;
    case SDL_GAMEPAD_BUTTON_START: return AK_START;       /* pause menu */
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return AK_THUMBL;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return AK_THUMBR;
    default: return 0;
    }
}

static void load_bindings(void) {
    for (int a = 0; a < ACT_COUNT; a++) {
        bind_key[a][0] = *S.key1[a] ? SDL_GetKeyFromName(S.key1[a]) : SDLK_UNKNOWN;
        bind_key[a][1] = *S.key2[a] ? SDL_GetKeyFromName(S.key2[a]) : SDLK_UNKNOWN;
        bind_pad[a] = *S.pad[a] ? SDL_GetGamepadButtonFromString(S.pad[a]) : SDL_GAMEPAD_BUTTON_INVALID;
    }
}

/* Zoom: the world map's magnifier button is touch-only, so the Zoom action presses it. It sits in the
 * bottom-right corner, 80 px in from both edges at 720p, scaling with the window height. */
static int zoom_release_in;   /* frames until the press is released */

static void press_zoom_button(void) {
    if (!strstr(rt_features_level_name(), "Level Select") || zoom_release_in) return;
    float s = game_h / 720.0f;
    pointer_event("NativePointerDown", 13, game_w - 80 * s, game_h - 80 * s);
    zoom_release_in = 3;
}

static void release_zoom_button(void) {
    if (zoom_release_in && --zoom_release_in == 0) {
        float s = game_h / 720.0f;
        pointer_event("NativePointerUp", 13, game_w - 80 * s, game_h - 80 * s);
    }
}

/* After a level, the summary's jump tips ("now try 5 jumps") wait for "tap to continue" and ignore
 * controller and keys. While the summary is up, Accept also taps an empty spot at the left edge. */
static int summary_release_in;

static void tap_summary(void) {
    if (!rt_features_level_complete() || summary_release_in) return;
    pointer_event("NativePointerDown", 15, game_w * 0.03f, game_h * 0.5f);
    summary_release_in = 3;
}

static void release_summary_tap(void) {
    if (summary_release_in && --summary_release_in == 0)
        pointer_event("NativePointerUp", 15, game_w * 0.03f, game_h * 0.5f);
}

/* Looking around the world map with the right stick: on a phone you drag the map with a finger, so the
 * stick drives a simulated finger drag (it starts moving in the same frame it touches down, so the game
 * sees a pan, never a tap on an island). */
static int pan_active;
static float pan_x, pan_y;

static void update_map_pan(float dt) {
    /* only on the zoomed-out overview: zoomed in, the game locks the camera to the island and a finger
     * on it is a press. Either stick pans (whichever is pushed further). */
    float rx = 0, ry = 0;
    if (rt_active_pad && !rt_features_menu_open() && rt_features_map_zoomed_out()) {
        float lx = SDL_GetGamepadAxis(rt_active_pad, SDL_GAMEPAD_AXIS_LEFTX) / 32767.0f;
        float ly = SDL_GetGamepadAxis(rt_active_pad, SDL_GAMEPAD_AXIS_LEFTY) / 32767.0f;
        rx = SDL_GetGamepadAxis(rt_active_pad, SDL_GAMEPAD_AXIS_RIGHTX) / 32767.0f;
        ry = SDL_GetGamepadAxis(rt_active_pad, SDL_GAMEPAD_AXIS_RIGHTY) / 32767.0f;
        if (lx * lx + ly * ly > rx * rx + ry * ry) { rx = lx; ry = ly; }
    }
    float mag = sqrtf(rx * rx + ry * ry);
    if (mag < 0.25f) {
        if (pan_active) { pointer_event("NativePointerUp", 14, pan_x, pan_y); pan_active = 0; }
        return;
    }
    float k = (mag - 0.25f) / 0.75f / mag;   /* outside the dead zone, 0..1 */
    float speed = 1100.0f * (game_h / 720.0f) * dt;
    if (!pan_active) {
        pan_x = game_w * 0.5f; pan_y = game_h * 0.5f;
        pointer_event("NativePointerDown", 14, pan_x, pan_y);
        pan_active = 1;
    }
    pan_x -= rx * k * speed;   /* look right = drag the map to the left */
    pan_y -= ry * k * speed;
    pointer_event("NativePointerMove", 14, pan_x, pan_y);
    if (pan_x < game_w * 0.1f || pan_x > game_w * 0.9f || pan_y < game_h * 0.1f || pan_y > game_h * 0.9f) {
        pointer_event("NativePointerUp", 14, pan_x, pan_y);   /* out of room: lift and put the finger back */
        pan_active = 0;
    }
}

/* Achievements: the trophy button opens the menu from the game's menus; the key does the same, but not
 * in the middle of a level (the game keeps running behind the menu). */
static void open_achievements(void) {
    const char *lvl = rt_features_level_name();
    if (*lvl && strncmp(lvl, "ui", 2)) { rt_features_toast("Open Achievements from the menus, not during a level"); return; }
    rt_features_achievements_open();
}

/* While the achievements menu is open it gets the input instead of the game. Returns 1 when the event
 * was used here. A mouse button held from pressing the game's trophy button still gets its release. */
static int menu_stick;
/* A held D-pad direction, shoulder button or stick keeps scrolling the achievements menu, like a
 * held key: after MENU_REPEAT_DELAY ms, one step every MENU_REPEAT_EVERY ms. */
#define MENU_REPEAT_DELAY 350
#define MENU_REPEAT_EVERY 60
static int menu_held = -1, menu_held_button = -1;   /* RT_MENU_* being repeated, and the button holding it */
static Uint64 menu_next_repeat;

static void menu_hold(int input, int button) {
    rt_features_menu_input(input);
    menu_held = input;
    menu_held_button = button;
    menu_next_repeat = SDL_GetTicks() + MENU_REPEAT_DELAY;
}

static void menu_release(void) { menu_held = menu_held_button = -1; }

static void menu_repeat(void) {
    if (menu_held < 0) return;
    if (!rt_features_menu_open()) { menu_release(); return; }
    Uint64 now = SDL_GetTicks();
    if (now < menu_next_repeat) return;
    rt_features_menu_input(menu_held);
    menu_next_repeat = now + MENU_REPEAT_EVERY;
}
static int menu_event(const SDL_Event *ev, int mouse_down) {
    switch (ev->type) {
    case SDL_EVENT_KEY_DOWN: {
        SDL_Keycode k = ev->key.key;
        if (k == SDLK_UP || k == SDLK_W) rt_features_menu_input(RT_MENU_UP);
        else if (k == SDLK_DOWN || k == SDLK_S) rt_features_menu_input(RT_MENU_DOWN);
        else if (k == SDLK_PAGEUP) rt_features_menu_input(RT_MENU_PAGE_UP);
        else if (k == SDLK_PAGEDOWN) rt_features_menu_input(RT_MENU_PAGE_DOWN);
        else if (!ev->key.repeat && (k == SDLK_ESCAPE || k == SDLK_BACKSPACE || k == SDLK_RETURN || k == SDLK_SPACE ||
                 k == bind_key[ACT_ACHIEVEMENTS][0] || k == bind_key[ACT_ACHIEVEMENTS][1]))
            rt_features_menu_input(RT_MENU_CLOSE);
        return 1;
    }
    case SDL_EVENT_KEY_UP: return 1;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        switch (ev->gbutton.button) {
        case SDL_GAMEPAD_BUTTON_DPAD_UP: menu_hold(RT_MENU_UP, ev->gbutton.button); break;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN: menu_hold(RT_MENU_DOWN, ev->gbutton.button); break;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: menu_hold(RT_MENU_PAGE_UP, ev->gbutton.button); break;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: menu_hold(RT_MENU_PAGE_DOWN, ev->gbutton.button); break;
        case SDL_GAMEPAD_BUTTON_EAST: case SDL_GAMEPAD_BUTTON_SOUTH: case SDL_GAMEPAD_BUTTON_START:
            menu_release(); rt_features_menu_input(RT_MENU_CLOSE); break;
        default:
            if (bind_pad[ACT_ACHIEVEMENTS] == ev->gbutton.button) rt_features_menu_input(RT_MENU_CLOSE);
        }
        return 1;
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        if (ev->gbutton.button == menu_held_button) menu_release();
        return 1;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        if (ev->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            int v = ev->gaxis.value, dir = v < -16000 ? -1 : v > 16000 ? 1 : (v > -8000 && v < 8000) ? 0 : menu_stick;
            if (dir != menu_stick) {
                if (dir) menu_hold(dir < 0 ? RT_MENU_UP : RT_MENU_DOWN, 1000);   /* 1000: the stick, not a button */
                else if (menu_held_button == 1000) menu_release();
            }
            menu_stick = dir;
        }
        return 1;
    case SDL_EVENT_MOUSE_WHEEL:
        rt_features_menu_input(ev->wheel.y > 0 ? RT_MENU_UP : RT_MENU_DOWN);
        return 1;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        float d = SDL_GetWindowPixelDensity(win);
        if (!rt_features_menu_inside(ev->button.x * d, ev->button.y * d)) rt_features_menu_input(RT_MENU_CLOSE);
        return 1;
    }
    case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_MOTION:
        return !mouse_down;
    }
    return 0;
}

/* Keyboard actions (rebindable) map onto the game's own keys: steering / menu left and right, accept
 * (the old "tap the middle"), and back. */
static void action(int a, int down) {
    switch (a) {
    case ACT_LEFT: game_key(AK_LEFT, down); break;
    case ACT_RIGHT: game_key(AK_RIGHT, down); break;
    case ACT_TAP: game_key(AK_CENTER, down); if (down) tap_summary(); break;
    case ACT_BACK: game_key(AK_BACK, down); break;
    case ACT_ZOOM: if (down) press_zoom_button(); break;
    case ACT_ACHIEVEMENTS: if (down) open_achievements(); break;
    case ACT_FULLSCREEN: if (down) want_fullscreen_toggle = 1; break;
    case ACT_SCREENSHOT: if (down) want_screenshot = 1; break;
    case ACT_TIMER: if (down) rt_features_toggle_timer(); break;
    case ACT_RESTART: game_key(AK_L1, down); break;   /* the game restarts a level on LB (or X) */
    }
}

static void hide_cursor_for_play(void) { if (S.hide_cursor) SDL_HideCursor(); }

/* ------------------------------------------------------------ launcher title art (--grab-title) */

/* The launcher's banner is the game's own title screen, rendered from the player's installed copy
 * in a hidden window. The game runs on a copy of the save so the real one is never touched. */
static int grab_has_file(void *ctx, const char *name, int is_dir) { if (!is_dir) *(int *)ctx = 1; return *(int *)ctx; }

typedef struct { const char *from, *to; int copy; } GrabCopy;

static int grab_copy_one(void *ctx, const char *name, int is_dir) {
    GrabCopy *c = ctx;
    if (is_dir) return 0;
    char a[OS_PATH], b[OS_PATH];
    os_join(b, sizeof b, c->to, name, NULL);
    if (c->copy) os_copy_file(os_join(a, sizeof a, c->from, name, NULL), b);
    else os_remove(b);
    return 0;
}

static void copy_save_for_grab(const char *from, const char *to) {
    os_mkdir(to);
    /* no save yet (never played): keep the grab's own copy, so a retry starts past the intro */
    int any = 0;
    os_list_dir(from, grab_has_file, &any);
    if (!any) return;
    GrabCopy c = {from, to, 0};
    os_list_dir(to, grab_copy_one, &c);     /* start from an empty copy */
    c.copy = 1;
    os_list_dir(from, grab_copy_one, &c);
}

/* Saves the frame if it shows something (assets stream in on other threads in real time, so the first
 * frames of the title screen can still be black). Returns 1 when saved. */
static int save_title_art(const char *path) {
    uint8_t *px = malloc((size_t)game_w * game_h * 4), *bgra = malloc((size_t)game_w * game_h * 4);
    rt_overlay_read_fb(target_fb, game_w, game_h, px);
    uint64_t sum = 0;
    for (size_t i = 0; i < (size_t)game_w * game_h; i += 7) sum += px[i * 4] + px[i * 4 + 1] + px[i * 4 + 2];
    double mean = sum / (3.0 * ((size_t)game_w * game_h / 7 + 1));
    if (mean < 25) { free(px); free(bgra); return 0; }
    for (int y = 0; y < game_h; y++) {
        const uint8_t *s = px + (size_t)(game_h - 1 - y) * game_w * 4;
        uint8_t *d = bgra + (size_t)y * game_w * 4;
        for (int x = 0; x < game_w; x++) { d[x * 4] = s[x * 4 + 2]; d[x * 4 + 1] = s[x * 4 + 1]; d[x * 4 + 2] = s[x * 4]; d[x * 4 + 3] = 255; }
    }
    int ok = rt_image_save_png(path, game_w, game_h, bgra);
    rt_log("title art %s (mean brightness %.0f)", ok ? "saved" : "could not be saved", mean);
    free(px);
    free(bgra);
    return 1;
}

static void set_window_icon(SDL_Window *w) {
    RtImage32 *img = rt_game_icon();
    if (!img) return;
    SDL_Surface *s = SDL_CreateSurfaceFrom(img->w, img->h, SDL_PIXELFORMAT_BGRA32, img->px, img->w * 4);
    if (s) { SDL_SetWindowIcon(w, s); SDL_DestroySurface(s); }
    rt_image_free(img);
}

/* ------------------------------------------------------------ main */

int main(int argc, char **argv) {
    const char *so = NULL, *apk_in = NULL, *save_in = "bdr_save", *shot = NULL, *dll = NULL, *renderer_arg = NULL;
    struct { int frame; float x, y; int dur; } taps[32];
    int n_taps = 0, play = 0, boot_menu = 0, vsync_set = 0, size_set = 0, scale_set = 0, frames = -1, headless = 0;
    int test_shot_frame = -1, test_menu_frame = -1, test_toast_frame = -1, n_pads = 0, step_hz = 60, grab = 0, grab_title_frame = -1, grab_rc = 1;
    char grab_out[OS_PATH] = "";
    const char *test_save = NULL;
    int max_rate = 0;
    struct { int frame, dur, axis, value; SDL_GamepadButton button; } pads[32];
    SDL_Joystick *virtual_pad = NULL;
    static char so_buf[OS_PATH], apk_buf[OS_PATH], save_buf[OS_PATH], dll_buf[OS_PATH];

    os_paths_init();
    rt_update_cleanup();

#ifdef _WIN32
    /* argv arrives in the ANSI code page; rebuild it as UTF-8 so any path works */
    int wargc;
    wchar_t **wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv) {
        argc = wargc;
        argv = calloc((size_t)argc + 1, sizeof *argv);
        for (int i = 0; i < argc; i++) {
            int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, NULL, 0, NULL, NULL);
            argv[i] = malloc((size_t)n);
            WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, argv[i], n, NULL, NULL);
        }
        LocalFree(wargv);
    }
#endif
    if (argc == 3 && !strcmp(argv[1], "--apply-update")) {   /* test: install a release zip over this copy */
        char err[256] = "";
        int ok = rt_update_apply_zip(argv[2], err, sizeof err);
        puts(ok ? "update applied" : err);
        return ok ? 0 : 1;
    }
    if (argc == 3 && !strcmp(argv[1], "--make-shortcut")) return rt_make_shortcut(argv[2]) ? 0 : 1;   /* test: in DIR */
    if (argc == 3 && !strcmp(argv[1], "--install")) return rt_install_cli(argv[2]);

    S = rt_settings_load();
    int w = S.width, h = S.height, vsync = S.vsync, fullscreen = S.fullscreen;
    scale_pct = S.render_scale;
    pixel_filter = S.pixel_filter;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--so") && i + 1 < argc) so = argv[++i];
        else if (!strcmp(argv[i], "--dll") && i + 1 < argc) dll = argv[++i];
        else if (!strcmp(argv[i], "--play")) play = 1;
        else if (!strcmp(argv[i], "--grab-title")) {   /* launcher banner: see copy_save_for_grab() */
            play = 1; grab = 1; force_target = 1;
            frames = 7200; vsync = 0; vsync_set = 1;
            w = 1920; h = 864; size_set = 1;   /* wide enough that the logo fits the banner's shape */
        }
        else if (!strcmp(argv[i], "--renderer") && i + 1 < argc) renderer_arg = argv[++i];
        else if (!strcmp(argv[i], "--apk") && i + 1 < argc) apk_in = argv[++i];
        else if (!strcmp(argv[i], "--save") && i + 1 < argc) save_in = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) { sscanf(argv[++i], "%dx%d", &w, &h); size_set = 1; }
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) { scale_pct = atoi(argv[++i]); scale_set = 1; }
        else if (!strcmp(argv[i], "--headless")) headless = 1;
        else if (!strcmp(argv[i], "--screenshot") && i + 1 < argc) shot = argv[++i];
        else if (!strcmp(argv[i], "--tap") && i + 1 < argc && n_taps < 32) {
            taps[n_taps].dur = 6;
            sscanf(argv[++i], "%d:%f,%f:%d", &taps[n_taps].frame, &taps[n_taps].x, &taps[n_taps].y, &taps[n_taps].dur);
            n_taps++;
        }
        else if (!strcmp(argv[i], "--novsync")) { vsync = 0; vsync_set = 1; }
        else if (!strcmp(argv[i], "--test-screenshot") && i + 1 < argc) test_shot_frame = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--test-achievements") && i + 1 < argc) test_menu_frame = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--test-toast") && i + 1 < argc) test_toast_frame = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--test-save") && i + 1 < argc) test_save = argv[++i];
        else if (!strcmp(argv[i], "--max-rate") && i + 1 < argc) max_rate = atoi(argv[++i]);   /* tests: steps per second cap */
        else if (!strcmp(argv[i], "--step") && i + 1 < argc) step_hz = atoi(argv[++i]);   /* fixed step for tests */
        else if (!strcmp(argv[i], "--pad") && i + 1 < argc && n_pads < 32) {
            /* scripted virtual controller: --pad FRAME:BUTTON[:HELD] (SDL button name) or FRAME:AXIS=VALUE[:HELD] (leftx, lefty, rightx, righty) */
            char what[32] = "";
            memset(&pads[n_pads], 0, sizeof pads[n_pads]);
            pads[n_pads].dur = 6;
            sscanf(argv[++i], "%d:%31[^:]:%d", &pads[n_pads].frame, what, &pads[n_pads].dur);
            char *eq = strchr(what, '=');
            if (eq) {   /* AXIS=VALUE, e.g. leftx=30000 or righty=-20000 */
                *eq = 0;
                pads[n_pads].axis = (int)SDL_GetGamepadAxisFromString(what) + 1;
                pads[n_pads].value = atoi(eq + 1);
            }
            else pads[n_pads].button = SDL_GetGamepadButtonFromString(what);
            n_pads++;
        }
        else if (!strcmp(argv[i], "-v")) rt_verbose = 1;
    }
    if (argc == 1) {
        play = 1;
        boot_menu = !S.skip_launcher || !rt_game_installed() || rt_game_needs_rebuild();
    }
    (void)vsync_set; (void)scale_set;
    int scripted = frames > 0;   /* automated test run: no backups, fixed window, no remembered position */
    rt_skip_videos = scripted && !vsync;   /* fixed-step tests run faster than real time */
    if (size_set || scripted) fullscreen = 0;
    if (scale_pct < 25) scale_pct = 25;
    if (scale_pct > 200) scale_pct = 200;

    if (!headless) {
        SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON, "1");        /* window icon from the exe's resources */
        SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON_SMALL, "1");
        /* tests: the scripted controller (--pad) still works while the test window is behind others */
        if (scripted && n_pads) SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMEPAD)) rt_fatal("SDL_Init: %s", SDL_GetError());
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
        SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_FRAMEBUFFER_SRGB_CAPABLE, 0);
        /* Renderer: the driver's own OpenGL ES ("native"), or ANGLE (OpenGL ES on Direct3D, bundled
         * libEGL.dll/libGLESv2.dll) for drivers without ES support. "auto" tries native first. */
        const char *renderer = renderer_arg ? renderer_arg : S.renderer;
        SDL_GLContext ctx = NULL;
        int msaa = scale_pct == 100 ? S.msaa : 0;   /* MSAA applies to the window; not to the scaled target */
        for (int attempt = 0; attempt < 4 && !ctx; attempt++) {
            int angle = !strcmp(renderer, "angle") || attempt >= 2;
            int use_msaa = msaa && !(attempt & 1);
            if (attempt >= 2 && !strcmp(renderer, "native")) break;
            if (!use_msaa && msaa && attempt == 1) rt_log("GL: retrying without anti-aliasing");
            if (angle) {
                SDL_SetHint(SDL_HINT_OPENGL_ES_DRIVER, "1");
#ifdef __APPLE__   /* ANGLE (Metal) ships inside the app, next to the program (Contents/MacOS) */
                char bin[OS_PATH], egl[OS_PATH], gles[OS_PATH];
                snprintf(bin, sizeof bin, "%s", os_exe_path());
                char *slash = strrchr(bin, '/');
                if (slash) *slash = 0;
                SDL_SetHint(SDL_HINT_EGL_LIBRARY, os_join(egl, sizeof egl, bin, "libEGL.dylib", NULL));
                SDL_SetHint(SDL_HINT_OPENGL_LIBRARY, os_join(gles, sizeof gles, bin, "libGLESv2.dylib", NULL));
#endif
            }
            SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS, use_msaa ? 1 : 0);
            SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, use_msaa ? msaa : 0);
            SDL_PropertiesID props = SDL_CreateProperties();
            SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "Bean Dreams");
            SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, w);
            SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, h);
            if (S.has_win_pos && !scripted) {
                SDL_Point pt = {S.win_x + 40, S.win_y + 40};
                if (SDL_GetDisplayForPoint(&pt)) {   /* only if that spot is still on a monitor */
                    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, S.win_x);
                    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, S.win_y);
                }
            }
            SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_OPENGL_BOOLEAN, true);
            SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, true);
            SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
            SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
            win = SDL_CreateWindowWithProperties(props);
            SDL_DestroyProperties(props);
            if (!win) rt_fatal("SDL_CreateWindow: %s", SDL_GetError());
            ctx = SDL_GL_CreateContext(win);
            if (!ctx) {
                rt_log("GL: %s OpenGL ES context%s failed: %s", angle ? "ANGLE" : "native", use_msaa ? " with MSAA" : "", SDL_GetError());
                SDL_DestroyWindow(win);
                win = NULL;
                if (!use_msaa && angle) break;
            } else {
                rt_log("GL: using %s OpenGL ES%s", angle ? "ANGLE" : "the driver's", use_msaa ? " with MSAA" : "");
            }
        }
        if (!ctx) rt_fatal("could not create an OpenGL ES 2.0 context (tried: %s). Update your graphics driver.", renderer);
        SDL_GL_MakeCurrent(win, ctx);
        SDL_GL_SetSwapInterval(vsync);
        if (!grab) {
            os_window_dark_titlebar(win);
            set_window_icon(win);   /* the game's own icon, from the player's APK */
        }
        int missing = rt_gl_load((rt_gl_loader)SDL_GL_GetProcAddress);
        if (missing) rt_log("GL: %d functions missing", missing);
        rt_overlay_init((void *(*)(const char *))SDL_GL_GetProcAddress);
        if (!grab && !scripted) rt_settings_overlay_init(win, ctx);
        if (!grab) {
            SDL_ShowWindow(win);
            SDL_GetWindowSizeInPixels(win, &win_w, &win_h);
            rt_overlay_begin(win_w, win_h);
            rt_overlay_clear(0.05f, 0.06f, 0.08f);
            rt_overlay_end();
            SDL_GL_SwapWindow(win);
        }
        if (boot_menu) {
            int boot_rc = rt_settings_overlay_boot(win);
            if (!boot_rc) {
                int do_restart = rt_settings_overlay_restart_requested();
                rt_settings_overlay_shutdown();
                SDL_Quit();
                if (do_restart) {
                    const char *reargv[] = {os_exe_path(), NULL};
                    os_spawn(reargv, os_exe_dir());
                }
                return 0;
            }
            S = rt_settings_load();
            w = S.width; h = S.height; vsync = S.vsync; fullscreen = S.fullscreen;
            scale_pct = S.render_scale; pixel_filter = S.pixel_filter;
            SDL_GL_SetSwapInterval(vsync);
            if (!fullscreen) SDL_SetWindowSize(win, w, h);
            set_window_icon(win);
        } else if (!grab && !scripted) {
            rt_settings_overlay_start_update_check();
        }
        if (fullscreen) {
            if (S.fullscreen_exclusive) {
                SDL_DisplayMode mode;
                if (SDL_GetClosestFullscreenDisplayMode(SDL_GetDisplayForWindow(win), w, h, 0, true, &mode))
                    SDL_SetWindowFullscreenMode(win, &mode);
            }
            SDL_SetWindowFullscreen(win, true);
            SDL_SyncWindow(win);
        }
        SDL_GetWindowSizeInPixels(win, &win_w, &win_h);
        typedef const char *(*getstr)(unsigned);
        getstr gs = (getstr)SDL_GL_GetProcAddress("glGetString");
        rt_log("GL: %s | %s | %s", gs(0x1F00), gs(0x1F01), gs(0x1F02));
        update_render_target();
        if (scale_pct != 100) rt_log("render scale %d%%: game renders at %dx%d", scale_pct, game_w, game_h);
    } else {
        win_w = game_w = w;
        win_h = game_h = h;
    }

    if (play) {
        /* installed game: everything lives in game\ next to the executable */
        const char *g = os_game_dir();
        char p[OS_PATH];
        if (!rt_game_installed()) {
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "Bean Dreams Recomp",
                                     "Bean Dreams is not installed yet. Start BeanDreamsRecomp and choose your APK.", NULL);
            if (win) { rt_settings_overlay_shutdown(); SDL_Quit(); }
            return 1;
        }
        if (rt_game_needs_rebuild()) {
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "Bean Dreams Recomp",
                                     "This version of Bean Dreams Recomp needs to rebuild the game. Start BeanDreamsRecomp "
                                     "and click Rebuild.", NULL);
            if (win) { rt_settings_overlay_shutdown(); SDL_Quit(); }
            return 1;
        }
        so = os_join(so_buf, sizeof so_buf, g, "libKumoGame.so", NULL);
        apk_in = os_join(apk_buf, sizeof apk_buf, g, "bean-dreams.apk", NULL);
#if defined(_WIN32)
        dll = os_join(dll_buf, sizeof dll_buf, g, "bdr_game.dll", NULL);
#elif defined(__APPLE__)
        dll = os_join(dll_buf, sizeof dll_buf, g, "bdr_game.dylib", NULL);
#else
        dll = os_join(dll_buf, sizeof dll_buf, g, "bdr_game.so", NULL);
#endif
        save_in = os_join(save_buf, sizeof save_buf, g, "save", NULL);
        if (test_save) save_in = test_save;   /* tests: a separate save folder, never the player's */
        rt_log_set_path(os_join(p, sizeof p, g, "bdr_runtime.log", NULL));
        if (grab) {
            char from[OS_PATH];
            os_join(from, sizeof from, g, "save", NULL);
            os_join(p, sizeof p, g, "cache", "title-save", NULL);
            copy_save_for_grab(from, p);
            snprintf(save_buf, sizeof save_buf, "%s", p);
            save_in = save_buf;
            rt_log_set_path(os_join(p, sizeof p, g, "cache", "title.log", NULL));
            os_join(grab_out, sizeof grab_out, g, "cache", "launcher_title.png", NULL);
            force_target = 1;
        }
        rt_interactive = !scripted;
        if (!scripted && S.backups > 0) rt_saves_backup(S.backups);
    }
    if (!so || !apk_in || !dll) {
        fprintf(stderr, "usage: BeanDreamsRecomp [--play | --install APK | --dll D --so S --apk A] [options]\n");
        if (win) { rt_settings_overlay_shutdown(); SDL_Quit(); }
        return 2;
    }
    if (headless && frames < 0) frames = 600;
    char apk[1024], save[1024];
    os_mkdir(save_in);
    if (!full_path(apk_in, apk, sizeof apk) || !full_path(save_in, save, sizeof save)) rt_fatal("bad path");
    to_slashes(apk);
    to_slashes(save);
    strcat(save, "/");
    rt_load_game_dll(dll);
    rt_install_crash_handler();
    load_bindings();

    rt_load_image(so);
    rt_jni_init();
    rt_stdio_init();
    rt_fs_init(apk, save);
    rt_apk_init(apk);
    if (!headless) rt_audio_init();
    rt_features_init(&S, win_w, win_h);
    if (grab) rt_audio_master_volume(0);

    uint64_t *init = PTR(rt_img.base + rt_img.init_array);
    rt_log("running %llu static constructors", (unsigned long long)rt_img.init_count);
    for (uint64_t i = 0; i < rt_img.init_count; i++) {
        if (init[i] == 0 || init[i] == ~0ull) continue;
        rt_call(init[i], 3, 0ull, 0ull, 0ull);
    }

    CPU *c = rt_cpu();
    env = rt_jni_env();
    resp = rt_jni_responder();

    /* NativeInit(env, clazz, responder, String bundle, String docs, int w, int h, String, String, int) */
    rt_log("NativeInit(%dx%d)", game_w, game_h);
    c->sp -= 16;
    uint64_t *stack = PTR(c->sp);
    stack[0] = rt_jni_new_string("Windows");
    stack[1] = 0;
    c->x[0] = env; c->x[1] = clazz; c->x[2] = resp;
    /* Virtual paths (see libc_io.c). The game splits bundle paths at ".apk/": the zip file, then
     * the folder inside it, so assets resolve to /bdr/bundle.apk + assets/Media/... */
    c->x[3] = rt_jni_new_string("/bdr/bundle.apk/assets");
    c->x[4] = rt_jni_new_string("/bdr/save/");
    c->x[5] = (uint64_t)game_w; c->x[6] = (uint64_t)game_h;
    c->x[7] = rt_jni_new_string("en");
    rt_call_cpu(c, entry("NativeInit"));
    c->sp += 16;

    call_entry("NativeResized", 5, (uint64_t)game_w, (uint64_t)game_h);
    call_entry("NativeActivate", 3, 0, 0);
    rt_log("running");
    if (win && !scripted) hide_cursor_for_play();
    if (win && n_pads) {   /* test: a virtual controller driven by --pad */
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.name = "Bean Dreams Recomp test controller";
        SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
        virtual_pad = id ? SDL_OpenJoystick(id) : NULL;
        rt_log("test controller %s", virtual_pad ? "attached" : SDL_GetError());
    }

    uint64_t last = SDL_GetTicksNS(), start_ns = last;
    const float LOGIC_STEP = 1.0f / 60.0f;
    float logic_acc = LOGIC_STEP;
    uint64_t total_steps = 0, presented = 0;
    double video_secs = 0;
    int running = 1, mouse_down = 0;
    for (int f = 0; running && (frames < 0 || f < frames); f++) {
        uint64_t frame_start = SDL_GetTicksNS();
        if (f == test_shot_frame) want_screenshot = 1;
        if (f == test_menu_frame) rt_features_achievements_open();
        if (f == test_toast_frame) { rt_features_test_toast(0); rt_features_test_toast(5); }
        for (int k = 0; virtual_pad && k < n_pads; k++) {
            if (f != pads[k].frame && f != pads[k].frame + pads[k].dur) continue;
            int on = f == pads[k].frame;
            if (pads[k].axis) SDL_SetJoystickVirtualAxis(virtual_pad, pads[k].axis - 1, (Sint16)(on ? pads[k].value : 0));
            else SDL_SetJoystickVirtualButton(virtual_pad, pads[k].button, on);
        }
        if (win) {
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_EVENT_QUIT) { running = 0; break; }
                if (ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
                    win_w = ev.window.data1; win_h = ev.window.data2;
                    update_render_target();
                    call_entry("NativeResized", 5, (uint64_t)game_w, (uint64_t)game_h);
                    continue;
                }
                if (rt_settings_overlay_open() && rt_settings_overlay_event(&ev)) continue;
                if (!scripted && !grab && ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat && ev.key.key == SDLK_F1) {
                    if (rt_features_menu_open()) rt_features_menu_input(RT_MENU_CLOSE);
                    rt_settings_overlay_toggle();
                    for (int k = 0; k < 256; k++) if (key_holds[k]) { key_holds[k] = 0; key_event(k, 0); }
                    memset(sticks, 0, sizeof sticks);
                    continue;
                }
                if (rt_features_menu_open() && menu_event(&ev, mouse_down)) continue;
                int video = rt_video_playing();
                switch (ev.type) {
                case SDL_EVENT_QUIT: running = 0; break;
                case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                    win_w = ev.window.data1; win_h = ev.window.data2;
                    update_render_target();
                    call_entry("NativeResized", 5, (uint64_t)game_w, (uint64_t)game_h);
                    break;
                case SDL_EVENT_WINDOW_FOCUS_LOST: call_entry("NativeDeactivate", 3, 0, 0); break;
                case SDL_EVENT_WINDOW_FOCUS_GAINED: call_entry("NativeActivate", 3, 0, 0); break;
                case SDL_EVENT_GAMEPAD_ADDED: {   /* every controller works; rumble goes to the last one used */
                    SDL_Gamepad *pad = SDL_OpenGamepad(ev.gdevice.which);
                    if (pad && !rt_active_pad) rt_active_pad = pad;
                    if (pad) {
                        SDL_GamepadType t = SDL_GetGamepadType(pad);
                        const char *name = SDL_GetGamepadName(pad);
                        rt_log("controller connected: %s (type %d)", name ? name : "?", (int)t);
                        if (rt_pad_is_playstation(t)) SDL_SetGamepadLED(pad, 0x40, 0xD0, 0x30);   /* bean green */
                        if (!scripted) rt_features_toast(rt_pad_is_playstation(t) ? "PlayStation controller connected"
                                                                                   : "Controller connected");
                    }
                    break;
                }
                case SDL_EVENT_GAMEPAD_REMOVED: {
                    SDL_Gamepad *pad = SDL_GetGamepadFromID(ev.gdevice.which);
                    if (pad == rt_active_pad) {   /* release whatever it was holding */
                        rt_active_pad = NULL;
                        for (int k = 0; k < 256; k++) if (key_holds[k]) { key_holds[k] = 0; key_event(k, 0); }
                        memset(sticks, 0, sizeof sticks);
                    }
                    if (pad) SDL_CloseGamepad(pad);
                    break;
                }
                case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
                case SDL_EVENT_GAMEPAD_BUTTON_UP: {
                    int down = ev.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                    rt_active_pad = SDL_GetGamepadFromID(ev.gbutton.which);
                    if (video) { if (down) rt_video_stop(); break; }
                    hide_cursor_for_play();
                    dpad_mode = 1;
                    /* the game's own controller layout, plus the rebindable PC extras (fullscreen, screenshot, timer) */
                    game_key(pad_key((SDL_GamepadButton)ev.gbutton.button), down);
                    if (down && ev.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH) tap_summary();
                    for (int a = ACT_BACK + 1; a < ACT_COUNT; a++)
                        if (bind_pad[a] != SDL_GAMEPAD_BUTTON_INVALID && bind_pad[a] == ev.gbutton.button) action(a, down);
                    break;
                }
                case SDL_EVENT_GAMEPAD_AXIS_MOTION:
                    if ((ev.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHTX || ev.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHTY) &&
                        (ev.gaxis.value < -16000 || ev.gaxis.value > 16000))
                        rt_active_pad = SDL_GetGamepadFromID(ev.gaxis.which);   /* right stick: map panning */
                    /* the left stick works as a d-pad: steering, and moving through menus */
                    if ((ev.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || ev.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) &&
                        rt_features_map_zoomed_out()) {
                        /* zoomed-out world map: the left stick pans (update_map_pan) instead of moving the highlight */
                        if (ev.gaxis.value < -16000 || ev.gaxis.value > 16000) { rt_active_pad = SDL_GetGamepadFromID(ev.gaxis.which); dpad_mode = 1; }
                        int *st = stick_of(ev.gaxis.which), i = ev.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX ? 0 : 1;
                        if (st[i] < 0) game_key(i ? AK_UP : AK_LEFT, 0);
                        if (st[i] > 0) game_key(i ? AK_DOWN : AK_RIGHT, 0);
                        st[i] = 0;
                    } else if (ev.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || ev.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
                        /* Both axes are judged together. Up/Down only count when the stick points mostly up or
                         * down: a sideways push that drifts upward must not press Up, which some levels (riding
                         * a monster) use to jump. */
                        SDL_Gamepad *gp = SDL_GetGamepadFromID(ev.gaxis.which);
                        int x = gp ? SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX) : 0;
                        int y = gp ? SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY) : 0;
                        if (ev.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX) x = ev.gaxis.value; else y = ev.gaxis.value;
                        int ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
                        if (ax > 16000 || ay > 16000) { rt_active_pad = gp; dpad_mode = 1; }
                        int *cur = stick_of(ev.gaxis.which);
                        int want[2] = {cur[0], cur[1]};
                        /* horizontal: on past half-way, off near the centre */
                        if (ax > 16000) want[0] = x < 0 ? -1 : 1; else if (ax < 8000) want[0] = 0;
                        /* vertical: on past half-way and at least twice the sideways push (within ~27 degrees of
                         * straight up or down), off once it falls back or the push turns sideways */
                        if (ay > 16000 && ay >= 2 * ax) want[1] = y < 0 ? -1 : 1;
                        else if (ay < 8000 || ay < ax) want[1] = 0;
                        for (int i = 0; i < 2; i++) {
                            if (want[i] == cur[i]) continue;
                            int neg = i ? AK_UP : AK_LEFT, pos = i ? AK_DOWN : AK_RIGHT;
                            if (cur[i] < 0) game_key(neg, 0);
                            if (cur[i] > 0) game_key(pos, 0);
                            cur[i] = want[i];
                            if (want[i] < 0) game_key(neg, 1);
                            if (want[i] > 0) game_key(pos, 1);
                        }
                    }
                    break;
                case SDL_EVENT_KEY_DOWN:
                case SDL_EVENT_KEY_UP: {
                    if (ev.key.repeat) break;
                    int down = ev.type == SDL_EVENT_KEY_DOWN;
                    if (down && ev.key.key == SDLK_RETURN && (ev.key.mod & SDL_KMOD_ALT)) { want_fullscreen_toggle = 1; break; }
                    if (video) { if (down) rt_video_stop(); break; }
                    hide_cursor_for_play();
                    dpad_mode = 1;
                    int bound = 0;
                    for (int a = 0; a < ACT_COUNT; a++)
                        if (ev.key.key != SDLK_UNKNOWN && (bind_key[a][0] == ev.key.key || bind_key[a][1] == ev.key.key)) { action(a, down); bound = 1; }
                    if (!bound && ev.key.key == SDLK_UP) game_key(AK_UP, down);        /* menu navigation */
                    if (!bound && ev.key.key == SDLK_DOWN) game_key(AK_DOWN, down);
                    break;
                }
                case SDL_EVENT_MOUSE_BUTTON_DOWN:
                case SDL_EVENT_MOUSE_BUTTON_UP:
                case SDL_EVENT_MOUSE_MOTION: {
                    if (ev.type == SDL_EVENT_MOUSE_MOTION) SDL_ShowCursor();
                    if (video) { if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN) rt_video_stop(); break; }
                    /* window points -> window pixels -> game pixels (pillarbox offset, render scale) */
                    float density = SDL_GetWindowPixelDensity(win);
                    float k = game_w / (float)view_w;
                    float x = ((ev.type == SDL_EVENT_MOUSE_MOTION ? ev.motion.x : ev.button.x) * density - view_x) * k;
                    float y = (ev.type == SDL_EVENT_MOUSE_MOTION ? ev.motion.y : ev.button.y) * density * k;
                    if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev.button.button == SDL_BUTTON_LEFT) {
                        dpad_mode = 0;   /* back to touch-style menus */
                        mouse_down = 1; pointer_event("NativePointerDown", 0, x, y);
                    } else if (ev.type == SDL_EVENT_MOUSE_BUTTON_UP && ev.button.button == SDL_BUTTON_LEFT && mouse_down) {
                        mouse_down = 0; pointer_event("NativePointerUp", 0, x, y);
                    } else if (ev.type == SDL_EVENT_MOUSE_MOTION && mouse_down) {
                        pointer_event("NativePointerMove", 0, x, y);
                    }
                    break;
                }
                default: break;
                }
            }
            if (want_fullscreen_toggle) {
                want_fullscreen_toggle = 0;
                fullscreen = !fullscreen;
                SDL_SetWindowFullscreen(win, fullscreen);
            }
            if (rt_settings_overlay_take_closed()) {
                int old_w = S.width, old_h = S.height, old_fs = fullscreen, old_ex = S.fullscreen_exclusive;
                int old_scale = scale_pct, old_pf = pixel_filter;
                S = rt_settings_load();
                rt_features_update_settings(&S);
                load_bindings();
                vsync = S.vsync;
                SDL_GL_SetSwapInterval(vsync);
                fullscreen = S.fullscreen;
                if (fullscreen != old_fs || (fullscreen && S.fullscreen_exclusive != old_ex)) {
                    if (fullscreen && S.fullscreen_exclusive) {
                        SDL_DisplayMode mode;
                        if (SDL_GetClosestFullscreenDisplayMode(SDL_GetDisplayForWindow(win), S.width, S.height, 0, true, &mode))
                            SDL_SetWindowFullscreenMode(win, &mode);
                    } else if (fullscreen) {
                        SDL_SetWindowFullscreenMode(win, NULL);
                    }
                    SDL_SetWindowFullscreen(win, fullscreen);
                } else if (!fullscreen && (S.width != old_w || S.height != old_h)) {
                    SDL_SetWindowSize(win, S.width, S.height);
                }
                scale_pct = S.render_scale;
                pixel_filter = S.pixel_filter;
                if (scale_pct != old_scale || pixel_filter != old_pf) {
                    update_render_target();
                    call_entry("NativeResized", 5, (uint64_t)game_w, (uint64_t)game_h);
                }
                hide_cursor_for_play();
            }
            if (rt_settings_overlay_quit_requested() || rt_settings_overlay_restart_requested()) running = 0;
        }
        rt_platform_frame(entry);
        release_zoom_button();
        release_summary_tap();
        menu_repeat();
        {   /* the achievements menu just opened: let go of everything the game was holding */
            static int menu_was_open;
            int open = rt_features_menu_open();
            if (open && !menu_was_open) {
                for (int k = 0; k < 256; k++) if (key_holds[k]) { key_holds[k] = 0; key_event(k, 0); }
                memset(sticks, 0, sizeof sticks);
            }
            menu_was_open = open;
        }
        if (rt_quit_requested) running = 0;
        for (int k = 0; k < n_taps; k++) {
            if (f == taps[k].frame) pointer_event("NativePointerDown", 1, taps[k].x, taps[k].y);
            if (f == taps[k].frame + taps[k].dur) pointer_event("NativePointerUp", 1, taps[k].x, taps[k].y);
        }
        uint64_t now = SDL_GetTicksNS();
        float dt = (float)((now - last) / 1e9);
        last = now;
        if (dt > 0.25f) dt = 0.25f;
        update_map_pan(headless || (!vsync && scripted) ? 1.0f / (float)step_hz : dt);
        /* The game's logic is written for exactly 60 updates per second (jump counting and some
         * timers break at other rates), so it always advances in 1/60 s steps: several steps on a
         * slow frame, none on a fast one (then nothing new is presented). Scripted test runs use
         * exactly one step per frame. */
        int steps = 0;
        if (rt_settings_overlay_open()) {
            /* Freeze game logic while the F1 overlay is open so the bean cannot die in the background. */
            if (!target_fb) render(0.0f);
            logic_acc = 0;
            steps = 1;
        } else if (rt_video_playing()) { rt_video_frame(win_w, win_h); steps = 1; video_secs += dt; }   /* the game waits on isPlayingVideo */
        else if (headless || (!vsync && scripted)) {
            render(1.0f / (float)step_hz);
            steps = 1;
            total_steps++;
            if (max_rate > 0) {   /* keep scripted runs near a fixed real-time speed, so timings repeat */
                uint64_t due = start_ns + total_steps * 1000000000ull / (uint64_t)max_rate, t = SDL_GetTicksNS();
                if (due > t) SDL_DelayPrecise(due - t);
            }
        } else {
            logic_acc += dt;
            while (logic_acc >= LOGIC_STEP && steps < 4) { render(LOGIC_STEP); logic_acc -= LOGIC_STEP; steps++; }
            total_steps += (uint64_t)steps;
            if (logic_acc > LOGIC_STEP) logic_acc = 0;   /* too far behind: drop time rather than spiral */
        }
        if (!steps) {   /* nothing new to show yet: wait for the next logic step */
            SDL_DelayPrecise((uint64_t)((LOGIC_STEP - logic_acc) * 1e9));
            continue;
        }
        if (grab) {
            /* the title screen: wait for its intro animation, then keep the frame. A new save goes from
             * the intro straight into the first level instead; exit code 3 tells the launcher to retry
             * (the copied save then knows the intro was seen). */
            const char *lvl = rt_features_level_name();
            static uint64_t title_ns;
            if (strstr(lvl, "Title Screen")) {
                if (grab_title_frame < 0) { grab_title_frame = f; title_ns = SDL_GetTicksNS(); }
                /* at least 300 steps (the logo's intro animation) and 2.5 s of real time (loading) */
                if (f - grab_title_frame >= 300 && SDL_GetTicksNS() - title_ns > 2500000000ull && (f - grab_title_frame) % 20 == 0 &&
                    save_title_art(grab_out)) { grab_rc = 0; running = 0; }
            } else if (*lvl && strncmp(lvl, "ui", 2)) { grab_rc = 3; running = 0; }
        }
        if (win && !rt_video_playing()) present_render_target();
        if (win) rt_features_frame(win_w, win_h, dt);
        if (win && !grab && !scripted) rt_settings_overlay_draw(win_w, win_h);
        if (f == 0) rt_log("first frame rendered");
        if (win && want_screenshot) { want_screenshot = 0; rt_features_screenshot(win_w, win_h); }
        if (win && shot && frames > 0 && f == frames - 1) screenshot_bmp(shot, win_w, win_h);
        if (win) SDL_GL_SwapWindow(win);
        presented++;
        (void)frame_start;
    }
    double secs = (SDL_GetTicksNS() - start_ns) / 1e9;
    rt_log("exiting after %.1f s (%llu frames shown, %llu logic steps = %.1f/s outside videos)", secs,
           (unsigned long long)presented, (unsigned long long)total_steps, secs > video_secs ? total_steps / (secs - video_secs) : 0.0);
    if (win && !fullscreen && !scripted) {
        int x, y;
        if (SDL_GetWindowPosition(win, &x, &y)) rt_settings_save_window(x, y);
    }
    int do_restart = rt_settings_overlay_restart_requested();
    rt_features_shutdown();
    if (win) { rt_settings_overlay_shutdown(); SDL_Quit(); }
    if (do_restart) {
        const char *reargv[] = {os_exe_path(), NULL};
        os_spawn(reargv, os_exe_dir());
    }
    return grab ? grab_rc : 0;
}
