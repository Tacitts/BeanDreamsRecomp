/* Extras on top of the game: speedrun timer, achievement log + pop-ups, PNG screenshots,
 * controller rumble and Discord presence updates. Game events come from entry hooks the
 * translator inserts into specific game functions (see ENTRY_HOOKS in recomp/emitter.py). */
#include "rt.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "os.h"
#include <SDL3/SDL.h>

SDL_Gamepad *rt_active_pad;      /* set by the input code in main.c */

/* 1 for a PlayStation controller (button labels Cross/Circle/Square/Triangle) */
int rt_pad_is_playstation(int t) {
    return t == SDL_GAMEPAD_TYPE_PS3 || t == SDL_GAMEPAD_TYPE_PS4 || t == SDL_GAMEPAD_TYPE_PS5;
}

static RtSettings S;
static int timer_on;
/* Timer runs on game time (logic steps), so it matches what the game simulates and pauses during
 * loading and videos. */
static double game_clock, level_start, level_end;
static double last_level_time = -1;
static uint64_t last_level_shown;
static char level_name[128] = "";
static uint64_t map_camera;   /* world map camera controller, see bdr_hook_map_zoom */

/* ------------------------------------------------------------ level names (game\levels.tsv) */

typedef struct { char file[64], category[64], name[96]; } LevelInfo;
static LevelInfo *levels;
static int n_levels;

static void load_levels(void) {
    char p[OS_PATH];
    os_join(p, sizeof p, os_game_dir(), "levels.tsv", NULL);
    FILE *f = os_fopen(p, "rb");
    if (!f) return;
    char line[512];
    int cap = 256;
    levels = calloc((size_t)cap, sizeof *levels);
    while (fgets(line, sizeof line, f) && n_levels < cap) {
        line[strcspn(line, "\r\n")] = 0;
        char *a = strtok(line, "\t"), *b = strtok(NULL, "\t"), *c = strtok(NULL, "\t");
        if (!a) continue;
        LevelInfo *l = &levels[n_levels++];
        snprintf(l->file, sizeof l->file, "%s", a);
        snprintf(l->category, sizeof l->category, "%s", b ? b : "");
        snprintf(l->name, sizeof l->name, "%s", c ? c : "");
    }
    fclose(f);
}

static const LevelInfo *find_level(const char *path) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    for (int i = 0; i < n_levels; i++) if (!strcmp(levels[i].file, base)) return &levels[i];
    return NULL;
}

/* ------------------------------------------------------------ toasts */

typedef struct { char text[160], sub[160]; uint64_t start; int ach; } Toast;   /* ach: achievement index or -1 */
static Toast toasts[4];
static int n_toasts;

static void toast_add2(const char *text, const char *sub, int ach) {   /* sub: a second, smaller line or NULL */
    if (n_toasts == 4) { memmove(toasts, toasts + 1, sizeof toasts[0] * 3); n_toasts = 3; }
    snprintf(toasts[n_toasts].text, sizeof toasts[0].text, "%s", text);
    snprintf(toasts[n_toasts].sub, sizeof toasts[0].sub, "%s", sub ? sub : "");
    toasts[n_toasts].start = SDL_GetTicksNS();
    toasts[n_toasts].ach = ach;
    n_toasts++;
}

static void toast_add(const char *text, int ach) { toast_add2(text, NULL, ach); }

void rt_features_toast(const char *text) { toast_add(text, -1); }

/* ------------------------------------------------------------ hooks from translated code */

/* libc++ std::string (NDK, little-endian): short form = size<<1 in byte 0, chars from byte 1;
 * long form = bit 0 set, size at +8, data pointer at +16. */
static void guest_string(uint64_t addr, char *out, size_t cap) {
    const uint8_t *p = PTR(addr);
    const char *data;
    size_t n;
    if (p[0] & 1) { n = *(const uint64_t *)(p + 8); data = PTR(*(const uint64_t *)(p + 16)); }
    else { n = p[0] >> 1; data = (const char *)p + 1; }
    if (n >= cap) n = cap - 1;
    memcpy(out, data, n);
    out[n] = 0;
}

/* The game's 31 Google Play achievements: official names and descriptions (as listed for the Android
 * version on exophase.com), in the store's order, keyed by the game's internal IDs. */
static const RtAchievement ACHIEVEMENTS[] = {
    {"bq2_firststep", "A First Step", "Beat Fortune Fields 1."},
    {"bq2_fruitsalad", "Fruit Salad", "Collect all the Fruit in Fortune Fields 2."},
    {"bq2_aircontrol", "Air Control", "Find the Axolotl in Fortune Fields 5."},
    {"bq2_pipedream", "Pipe Dream", "Get the Golden Jump Badge on Brickworks 2."},
    {"bq2_freejumps", "Free Jumps!", "Get the Golden Jump Badge in Fortune Fields 6."},
    {"bq2_multitasker", "Multitasker", "Get the Golden Jump Badge and the Axolotl at the same time in Fun Factory 1."},
    {"bq2_patience", "Patience", "Jump on all enemies in Mystic Gardens 2."},
    {"bq2_needaboost", "Need a Boost?", "Get all the Fruit on Fun Factory 3."},
    {"bq2_bffs", "Ride-ception", "Ride on a Goat riding on a Dragon riding on the wind."},
    {"bq2_rampclimber", "Ramp Climber", "Get the Axolotl on Fun Factory 6."},
    {"bq2_highdiving", "High Diving", "Get the Axolotl on Bath House 2."},
    {"bq2_tripleplay", "Triple Play", "Get the Golden Jump Badge and the Axolotl and all the Fruit on Candy Kingdom 5."},
    {"bq2_atightsqueeze", "A Tight Squeeze", "Get the Golden Jump Badge on Candy Kingdom 2."},
    {"bq2_launchcontrol", "Launch Control", "Get the Axolotl on Beach Bazaar 3."},
    {"bq2_negativespace", "Negative Space", "Find the Axolotl in Dungeon of Dreams 4."},
    {"bq2_goaljumper", "Goal Jumper", "Jump over the goal on Brickworks 6."},
    {"bq2_trafficstop", "Traffic Stop", "Jump on top of a traffic light in Brickworks 4."},
    {"bq2_sneaky", "Sneaky", "Find the hidden path in Marble Mountain 1."},
    {"bq2_swim", "Refreshing", "Go for a swim!"},
    {"bq2_soliddefence", "Solid Defence", "Find the Axolotl in Temple of the Dragon 3."},
    {"bq2_spicy", "Spicy", "Find and use the Chilli Pepper."},
    {"bq2_wallclimber", "Wallclimber", "Find and use the Ninja Boots."},
    {"bq2_magnets", "Stuck On You", "Magnets, how do they work?"},
    {"bq2_crushingvictory", "Crushing Victory", "Crush an enemy with a block."},
    {"bq2_crushingdefeat", "Crushing Defeat", "Die by being crushed."},
    {"bq2_rustillthere", "Are You Still There?", "Jump 99 times in one level."},
    {"bq2_win1", "You Are Win For Now", "Beat the last level of the game."},
    {"bq2_blockbreaker", "Fastidious", "Break every breakable block in Marble Mountain."},
    {"bq2_nochilli", "Chilli Out", "Beat Dungeon of Dreams 5 without collecting the Chilli Pepper."},
    {"bq2_stacker", "Stacker", "Collect the Axolotl in Brickworks 2 without using a pipe."},
    {"bq2_totemclimb", "Totem Tip Top", "How'd you get up there?!"},
};

const RtAchievement *rt_achievements(int *count) {
    *count = (int)(sizeof ACHIEVEMENTS / sizeof *ACHIEVEMENTS);
    return ACHIEVEMENTS;
}

/* Name for an achievement ID ("bq2_wallclimber" -> "Wallclimber"); other IDs the game reports
 * (e.g. its rating-prompt markers) fall back to the ID without the prefix. */
const char *rt_achievement_title(const char *id) {
    static char buf[96];
    for (unsigned i = 0; i < sizeof ACHIEVEMENTS / sizeof *ACHIEVEMENTS; i++)
        if (!strcmp(id, ACHIEVEMENTS[i].id)) return ACHIEVEMENTS[i].title;
    const char *s = strncmp(id, "bq2_", 4) ? id : id + 4;
    int world = 0;
    char sub[8] = "";
    if (!strncmp(s, "world", 5) && strstr(s, "_par") && sscanf(s + 5, "%d%7[a-z]", &world, sub) >= 1) {
        snprintf(buf, sizeof buf, "World %d%s: Par", world, sub);
        return buf;
    }
    snprintf(buf, sizeof buf, "%s", s);
    return buf;
}

/* ------------------------------------------------------------ achievement icons
 * One PNG per achievement, from game/achievement-icons (the player's own) or achievement-icons next to the
 * program (shipped, from runtime/res/achievement-icons), named after it: "Free Jumps!.png", "free jumps.png" or
 * "bq2_freejumps.png" all match,
 * since names are compared on letters and digits only. */

static void icon_key(const char *s, char *out, size_t cap) {
    size_t n = 0;
    for (; *s && n + 1 < cap; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch >= 'A' && ch <= 'Z') out[n++] = (char)(ch - 'A' + 'a');
        else if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) out[n++] = (char)ch;
    }
    out[n] = 0;
}

typedef struct { char want_title[96], want_id[96], found[OS_PATH]; } IconFind;

static int icon_find_cb(void *ctx, const char *name, int is_dir) {
    IconFind *f = ctx;
    size_t n = strlen(name);
    if (is_dir || n < 5 || SDL_strcasecmp(name + n - 4, ".png")) return 0;
    char base[OS_PATH], key[96];
    snprintf(base, sizeof base, "%.*s", (int)(n - 4), name);
    icon_key(base, key, sizeof key);
    if (*key && (!strcmp(key, f->want_title) || !strcmp(key, f->want_id))) {
        snprintf(f->found, sizeof f->found, "%s", name);
        return 1;   /* stop */
    }
    return 0;
}

int rt_achievement_icon_path(const char *id, char *out, size_t cap) {
    /* the player's own copies first, then the ones that ship next to the program */
    char dirs[2][OS_PATH];
    os_join(dirs[0], OS_PATH, os_game_dir(), "achievement-icons", NULL);
    os_join(dirs[1], OS_PATH, os_exe_dir(), "achievement-icons", NULL);
    for (int d = 0; d < 2; d++) {
        IconFind f = {{0}};
        icon_key(rt_achievement_title(id), f.want_title, sizeof f.want_title);
        icon_key(id, f.want_id, sizeof f.want_id);
        os_list_dir(dirs[d], icon_find_cb, &f);
        if (f.found[0]) { os_join(out, cap, dirs[d], f.found, NULL); return 1; }
    }
    return 0;
}

RtImage32 *rt_achievement_icon(const char *id) {
    char p[OS_PATH];
    return rt_achievement_icon_path(id, p, sizeof p) ? rt_image_load(p) : NULL;
}

static int achievement_index(const char *id) {
    for (int i = 0; i < (int)(sizeof ACHIEVEMENTS / sizeof *ACHIEVEMENTS); i++)
        if (!strcmp(id, ACHIEVEMENTS[i].id)) return i;
    return -1;
}

/* GL textures of the icons for the overlay, made on first use (GL thread); 0 = no icon */
static unsigned ach_tex[64];
static signed char ach_tex_state[64];   /* 0 not tried, 1 loaded, -1 none */

static unsigned achievement_texture(int k) {
    if (k < 0 || k >= 64) return 0;
    if (!ach_tex_state[k]) {
        ach_tex_state[k] = -1;
        RtImage32 *img = rt_achievement_icon(ACHIEVEMENTS[k].id);
        if (img) {
            for (int i = 0; i < img->w * img->h; i++) {   /* BGRA -> RGBA */
                uint8_t *p = img->px + i * 4, t = p[0];
                p[0] = p[2];
                p[2] = t;
            }
            ach_tex[k] = rt_overlay_texture(img->w, img->h, img->px, 0);
            ach_tex_state[k] = ach_tex[k] ? 1 : -1;
            rt_image_free(img);
        }
    }
    return ach_tex_state[k] > 0 ? ach_tex[k] : 0;
}

static void record_achievement(const char *id) {
    if (!*id) return;
    char p[OS_PATH];
    os_join(p, sizeof p, os_game_dir(), "achievements.txt", NULL);
    /* already logged? */
    FILE *f = os_fopen(p, "rb");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f)) if (strstr(line, id)) { fclose(f); return; }
        fclose(f);
    }
    f = os_fopen(p, "ab");
    if (f) {
        int y, mo, d, h, mi;
        os_local_time(&y, &mo, &d, &h, &mi, NULL, NULL);
        fprintf(f, "%04d-%02d-%02d %02d:%02d  %s\r\n", y, mo, d, h, mi, id);
        fclose(f);
    }
    rt_log("achievement: %s", id);
    if (S.toasts) {
        char msg[160];
        snprintf(msg, sizeof msg, "Achievement unlocked: %s", rt_achievement_title(id));
        int a = achievement_index(id);
        toast_add2(msg, a >= 0 ? ACHIEVEMENTS[a].description : NULL, a);
    }
}

void bdr_hook_give_achievement(CPU *c) {   /* App::BeanGameManager::GiveAchievement(const std::string &) */
    char id[128];
    guest_string(c->x[1], id, sizeof id);
    record_achievement(id);
}

/* ZAchievement::AndroidAchievementManager::SetPending(const std::vector<std::string> &ids, ...):
 * level-completion achievements (e.g. bq2_firststep, the par ones) reach the platform only here. */
void bdr_hook_achievements_pending(CPU *c) {
    const uint64_t *v = PTR(c->x[1]);
    for (uint64_t it = v[0]; it < v[1] && it - v[0] < 24 * 256; it += 24) {
        char id[128];
        guest_string(it, id, sizeof id);
        record_achievement(id);
    }
}

void bdr_hook_level_change(CPU *c) {
    map_camera = 0;
    char path[256];
    guest_string(c->x[1], path, sizeof path);
    const LevelInfo *l = find_level(path);
    if (l && *l->name) snprintf(level_name, sizeof level_name, "%s%s%s", l->category, *l->category ? " - " : "", l->name);
    else level_name[0] = 0;
    level_start = game_clock;
    level_end = 0;
    rt_log("level: %s (%s)", path, level_name);
    if (l && strncmp(l->category, "ui", 2)) rt_discord_update("Playing Bean Dreams", level_name);
    else rt_discord_update("Playing Bean Dreams", "In the menus");
}

const char *rt_features_level_name(void) { return level_name; }

/* 1 from the moment a level is completed (its summary screen) until the next level loads */
int rt_features_level_complete(void) { return level_end != 0; }

/* The world map's camera controller, remembered when it sets its zoom level; its current level is the
 * int at +0x168 (0 = zoomed in on an island, 1 = the overview). Forgotten whenever the level changes. */
void bdr_hook_map_zoom(CPU *c) { map_camera = c->x[0]; }

int rt_features_map_zoomed_out(void) {
    if (!map_camera || !strstr(level_name, "Level Select")) return 0;
    return *(const int *)PTR(map_camera + 0x168) == 1;
}

/* Premium islands open in the usual order. With Premium owned, the game opens every Premium island at
 * once: buying it marks all their bridges as bought, and LevelSelectController::CanUnlockIsland
 * answers yes for a Premium island whatever is around it. The port puts the usual rule back: a
 * Premium island opens only once the island before it (where its bridge starts) is open. */
static uint64_t f_bridge_iap, f_bridge_before, f_island_iap, f_island_before, f_island_unlocked, f_bridge_state,
    f_bridge_unavailable;

static int premium_order_ready(void) {
    if (!f_bridge_iap) {
        f_bridge_iap = rt_symbol("_ZNK3App17LevelSelectBridge10IsUsingIapEv");
        f_bridge_before = rt_symbol("_ZNK3App17LevelSelectBridge15GetIslandBeforeEv");
        f_island_iap = rt_symbol("_ZNK3App20LevelSelectIslandBox19IsUnlockableWithIapEv");
        f_island_before = rt_symbol("_ZNK3App20LevelSelectIslandBox15GetIslandBeforeEv");
        f_island_unlocked = rt_symbol("_ZNK3App20LevelSelectIslandBox10IsUnlockedEv");
        f_bridge_state = rt_symbol("_ZN3App17LevelSelectBridge8SetStateENS_22LevelSelectBridgeState4TypeE");
        f_bridge_unavailable = rt_symbol("_ZN3App17LevelSelectBridge15ShowUnavailableEv");
    }
    return f_bridge_iap && f_bridge_before && f_island_iap && f_island_before && f_island_unlocked &&
           f_bridge_state && f_bridge_unavailable;
}

/* Map set-up, just before LevelSelectController::HandleExistingBricks(bought_bridges, ...): a Premium
 * bridge marked as bought whose starting island is still locked goes back to locked. */
void bdr_hook_map_islands(CPU *c) {
    if (!premium_order_ready()) return;
    CPU saved = *c;   /* the game's own call continues after this with its arguments intact */
    uint64_t *bought = PTR(saved.x[1]);   /* std::vector<LevelSelectBridge *>: begin, end, capacity */
    for (int changed = 1; changed;) {   /* again until nothing changes, in case one depends on another */
        changed = 0;
        for (uint64_t it = bought[0]; it < bought[1];) {
            uint64_t bridge = *(uint64_t *)PTR(it), island = 0;
            if ((rt_call(f_bridge_iap, 1, bridge) & 1) && (island = rt_call(f_bridge_before, 1, bridge)) &&
                !(rt_call(f_island_unlocked, 1, island) & 1)) {
                rt_call(f_bridge_state, 2, bridge, (uint64_t)1);   /* LevelSelectBridgeState: 1 locked */
                rt_call(f_bridge_unavailable, 1, bridge);
                memmove(PTR(it), PTR(it + 8), bought[1] - it - 8);
                bought[1] -= 8;
                changed = 1;
            }
            else it += 8;
        }
    }
    *c = saved;
}

/* A void game function the port leaves out, e.g. LevelSelectController::ShowIapIsland (the Premium
 * purchase prompt): returns at once. */
int bdr_hook_skip(CPU *c) { (void)c; return 1; }

/* LevelSelectController::CanUnlockIsland(island, opening): no for a Premium island while the island
 * before it is locked and not among the islands opening now; anything else is the game's own answer. */
int bdr_hook_can_unlock_island(CPU *c) {
    if (!premium_order_ready()) return 0;
    CPU saved = *c;
    uint64_t island = saved.x[1], before = 0;
    int no = (rt_call(f_island_iap, 1, island) & 1) && !(rt_call(f_island_unlocked, 1, island) & 1) &&
             (before = rt_call(f_island_before, 1, island)) && !(rt_call(f_island_unlocked, 1, before) & 1);
    if (no) {
        const uint64_t *opening = PTR(saved.x[2]);   /* std::vector<LevelSelectIslandBox *> */
        for (uint64_t it = opening[0]; it < opening[1]; it += 8)
            if (*(const uint64_t *)PTR(it) == before) no = 0;
    }
    *c = saved;
    if (!no) return 0;
    c->x[0] = 0;
    return 1;
}

void bdr_hook_level_complete(CPU *c) {
    if (!level_end) {
        level_end = game_clock > 0 ? game_clock : 1e-9;
        last_level_time = level_end - level_start;
        last_level_shown = SDL_GetTicksNS();
        rt_log("level complete in %.3f s (args %d %d %d %d %d %d)", last_level_time, (int)c->x[1], (int)c->x[2],
               (int)c->x[3] & 1, (int)c->x[4], (int)c->x[5], (int)c->x[6] & 1);
    }
}

/* ------------------------------------------------------------ rumble (keyed off the game's sounds) */

static void on_sound(const char *name) {
    if (!S.rumble || !rt_active_pad) return;
    if (!strcmp(name, "beanDie")) SDL_RumbleGamepad(rt_active_pad, 0xC000, 0xC000, 320);
    else if (strstr(name, "explosion") || !strcmp(name, "brick_break") || !strcmp(name, "lock_shatter"))
        SDL_RumbleGamepad(rt_active_pad, 0x6000, 0x3000, 140);
    else if (!strcmp(name, "block_thud") || !strcmp(name, "bubble_pop")) SDL_RumbleGamepad(rt_active_pad, 0x2800, 0, 80);
}

/* ------------------------------------------------------------ screenshots (PNG) */

void rt_features_screenshot(int w, int h) {
    uint8_t *px = malloc((size_t)w * h * 4), *bgra = malloc((size_t)w * h * 4);
    rt_overlay_read_pixels(w, h, px);
    for (int y = 0; y < h; y++) {
        const uint8_t *s = px + (size_t)(h - 1 - y) * w * 4;
        uint8_t *d = bgra + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) { d[x * 4] = s[x * 4 + 2]; d[x * 4 + 1] = s[x * 4 + 1]; d[x * 4 + 2] = s[x * 4]; d[x * 4 + 3] = 255; }
    }
    free(px);
    char dir[OS_PATH], name[96], path[OS_PATH];
    os_join(dir, sizeof dir, os_data_dir(), "screenshots", NULL);
    os_mkdir(dir);
    int y, mo, d, hh, mi, se, ms;
    os_local_time(&y, &mo, &d, &hh, &mi, &se, &ms);
    snprintf(name, sizeof name, "Bean Dreams %04d-%02d-%02d %02d.%02d.%02d.%03d.png", y, mo, d, hh, mi, se, ms);
    os_join(path, sizeof path, dir, name, NULL);
    int ok = rt_image_save_png(path, w, h, bgra);
    free(bgra);
    rt_features_toast(ok ? "Screenshot saved" : "Screenshot failed");
    rt_log("screenshot %s: %s", ok ? "saved" : "failed", path);
}

/* ------------------------------------------------------------ frame */

void rt_features_init(const RtSettings *s, int win_w, int win_h) {
    (void)win_w; (void)win_h;
    S = *s;
    timer_on = s->timer;
    game_clock = level_start = 0;
    load_levels();
    rt_audio_set_sound_listener(on_sound);
    rt_audio_master_volume(s->volume / 100.0f);
    if (*s->discord_id) rt_discord_init(s->discord_id);
}

void rt_features_update_settings(const RtSettings *s) {
    S = *s;
    timer_on = s->timer;
    rt_audio_master_volume(s->volume / 100.0f);
}

void rt_features_step(float dt) { game_clock += dt; }

void rt_features_toggle_timer(void) {
    timer_on = !timer_on;
    rt_settings_save_timer(timer_on);
}

static void fmt_time(double t, char *out, size_t cap) {
    int m = (int)(t / 60);
    snprintf(out, cap, "%d:%05.2f", m, t - m * 60);
}

/* ------------------------------------------------------------ achievements menu
 * Opened by the game's trophy button (it asks Google Play to show achievements; the platform layer
 * sends that here) or the Achievements key. Drawn over the game; main.c sends it the input while open. */

static int menu_open, menu_sel, menu_top, menu_got;
static int menu_order[64];
static char menu_date[64][24];
static unsigned tex_check, tex_lock;
static float panel_x, panel_y, panel_w, panel_h;   /* window pixels, for mouse clicks */
#define MENU_ROWS 6

/* 64x64 badge: filled circle, with a check mark (earned) or a keyhole (locked). */
static unsigned make_badge(int earned) {
    enum { N = 64 };
    static uint8_t px[N * N * 4];
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            float cx = x + 0.5f - N / 2.0f, cy = y + 0.5f - N / 2.0f;
            float circ = N / 2.0f - 1 - sqrtf(cx * cx + cy * cy);
            float a = circ > 1 ? 1 : circ < 0 ? 0 : circ;
            float r = earned ? 0.36f : 0.22f, g = earned ? 0.75f : 0.22f, b = earned ? 0.23f : 0.26f;
            float mark = 0;
            if (earned) {   /* two thick strokes: (18,33)-(28,43) and (28,43)-(47,22) */
                const float seg[2][4] = {{18, 33, 28, 43}, {28, 43, 47, 22}};
                for (int s = 0; s < 2; s++) {
                    float ax = seg[s][0], ay = seg[s][1], bx = seg[s][2], by = seg[s][3];
                    float vx = bx - ax, vy = by - ay, t = ((x + 0.5f - ax) * vx + (y + 0.5f - ay) * vy) / (vx * vx + vy * vy);
                    t = t < 0 ? 0 : t > 1 ? 1 : t;
                    float dx = x + 0.5f - (ax + t * vx), dy = y + 0.5f - (ay + t * vy);
                    float m = 4.2f - sqrtf(dx * dx + dy * dy);
                    m = m > 1 ? 1 : m < 0 ? 0 : m;
                    if (m > mark) mark = m;
                }
            } else {        /* keyhole: a dot and a short bar */
                float d = 6.5f - sqrtf(cx * cx + (cy + 4) * (cy + 4));
                float bar = (fabsf(cx) < 3 && cy > -4 && cy < 12) ? 1 : 0;
                mark = d > 1 ? 1 : d < 0 ? bar : (d > bar ? d : bar);
                r = g = b = 0.22f;
            }
            float mr = earned ? 1 : 0.45f, mg = earned ? 1 : 0.45f, mb = earned ? 1 : 0.5f;
            uint8_t *p = px + (y * N + x) * 4;
            p[0] = (uint8_t)(255 * (r + (mr - r) * mark));
            p[1] = (uint8_t)(255 * (g + (mg - g) * mark));
            p[2] = (uint8_t)(255 * (b + (mb - b) * mark));
            p[3] = (uint8_t)(255 * a);
        }
    return rt_overlay_texture(N, N, px, 0);
}

int rt_features_menu_open(void) { return menu_open; }

/* tests: the pop-up for achievement `i`, as if it had just been earned */
void rt_features_test_toast(int i) {
    char msg[160];
    snprintf(msg, sizeof msg, "Achievement unlocked: %s", ACHIEVEMENTS[i].title);
    toast_add2(msg, ACHIEVEMENTS[i].description, i);
}

void rt_features_achievements_open(void) {
    int total;
    const RtAchievement *all = rt_achievements(&total);
    memset(menu_date, 0, sizeof menu_date);
    char p[OS_PATH];
    os_join(p, sizeof p, os_game_dir(), "achievements.txt", NULL);
    FILE *f = os_fopen(p, "rb");
    if (f) {
        char ln[256];
        while (fgets(ln, sizeof ln, f)) {
            ln[strcspn(ln, "\r\n")] = 0;
            char *sp = strstr(ln, "  ");
            if (!sp) continue;
            for (int k = 0; k < total && k < 64; k++)
                if (!strcmp(sp + 2, all[k].id) && !menu_date[k][0])
                    snprintf(menu_date[k], sizeof menu_date[k], "%.*s", (int)(sp - ln), ln);
        }
        fclose(f);
    }
    int n = 0;
    menu_got = 0;
    for (int k = 0; k < total && k < 64; k++) if (menu_date[k][0]) { menu_order[n++] = k; menu_got++; }
    for (int k = 0; k < total && k < 64; k++) if (!menu_date[k][0]) menu_order[n++] = k;
    menu_sel = menu_top = 0;
    menu_open = 1;
    rt_log("achievements menu opened (%d of %d earned)", menu_got, total);
}

void rt_features_menu_input(int cmd) {
    int total;
    rt_achievements(&total);
    switch (cmd) {
    case RT_MENU_CLOSE: menu_open = 0; return;
    case RT_MENU_UP: menu_sel--; break;
    case RT_MENU_DOWN: menu_sel++; break;
    case RT_MENU_PAGE_UP: menu_sel -= MENU_ROWS; break;
    case RT_MENU_PAGE_DOWN: menu_sel += MENU_ROWS; break;
    }
    if (menu_sel < 0) menu_sel = 0;
    if (menu_sel > total - 1) menu_sel = total - 1;
    if (menu_sel < menu_top) menu_top = menu_sel;
    if (menu_sel >= menu_top + MENU_ROWS) menu_top = menu_sel - MENU_ROWS + 1;
}

int rt_features_menu_inside(float x, float y) {
    return x >= panel_x && x < panel_x + panel_w && y >= panel_y && y < panel_y + panel_h;
}

static void draw_menu(int w, int h, float k) {
    int total;
    const RtAchievement *all = rt_achievements(&total);
    if (!tex_check) { tex_check = make_badge(1); tex_lock = make_badge(0); }
    rt_overlay_rect(0, 0, (float)w, (float)h, 0.02f, 0.02f, 0.05f, 0.72f);            /* dim the game */
    float pw = 900 * k, ph = 620 * k;
    if (pw > w - 40 * k) pw = w - 40 * k;
    float px = (w - pw) / 2, py = (h - ph) / 2;
    panel_x = px; panel_y = py; panel_w = pw; panel_h = ph;
    rt_overlay_rect(px, py, pw, ph, 0.11f, 0.11f, 0.14f, 0.97f);
    rt_overlay_rect(px, py, pw, 4 * k, 0.36f, 0.75f, 0.23f, 1);                         /* accent line */
    rt_overlay_text("Achievements", px + 32 * k, py + 26 * k, 1.05f * k, 1, 1, 1, 1);
    char line[96];
    snprintf(line, sizeof line, "%d of %d earned", menu_got, total);
    float lw = rt_overlay_text_width(line, 0.65f * k);
    rt_overlay_text(line, px + pw - 32 * k - lw, py + 36 * k, 0.65f * k, 0.75f, 0.75f, 0.8f, 1);
    float bx = px + 32 * k, bw = pw - 64 * k, by = py + 80 * k;
    rt_overlay_rect(bx, by, bw, 6 * k, 0.25f, 0.25f, 0.3f, 1);
    rt_overlay_rect(bx, by, bw * menu_got / (total ? total : 1), 6 * k, 0.36f, 0.75f, 0.23f, 1);

    float ry0 = py + 104 * k, rh = 72 * k;
    for (int i = 0; i < MENU_ROWS && menu_top + i < total; i++) {
        int idx = menu_top + i, a = menu_order[idx], on = menu_date[a][0] != 0;
        float ry = ry0 + i * rh;
        if (idx == menu_sel) rt_overlay_rect(px + 16 * k, ry + 2 * k, pw - 32 * k, rh - 4 * k, 0.2f, 0.22f, 0.28f, 1);
        else if (i) rt_overlay_rect(px + 32 * k, ry, pw - 64 * k, 1 * k < 1 ? 1 : 1 * k, 0.2f, 0.2f, 0.24f, 1);
        unsigned icon = achievement_texture(a);
        if (icon) {   /* the player's own icon: full colour when earned, dimmed when not, plus the small badge */
            float v = on ? 1 : 0.35f;
            rt_overlay_quad(icon, px + 28 * k, ry + 8 * k, 56 * k, 56 * k, 0, 0, 1, 1, v, v, v, on ? 1 : 0.8f);
            rt_overlay_quad(on ? tex_check : tex_lock, px + 66 * k, ry + 44 * k, 22 * k, 22 * k, 0, 0, 1, 1, 1, 1, 1, 1);
        } else {
            rt_overlay_quad(on ? tex_check : tex_lock, px + 32 * k, ry + 14 * k, 44 * k, 44 * k, 0, 0, 1, 1, 1, 1, 1, 1);
        }
        float tx = px + 96 * k;
        rt_overlay_text(all[a].title, tx, ry + 10 * k, 0.75f * k, on ? 1 : 0.62f, on ? 1 : 0.62f, on ? 1 : 0.66f, 1);
        rt_overlay_text(all[a].description, tx, ry + 40 * k, 0.5f * k, on ? 0.78f : 0.5f, on ? 0.8f : 0.5f, on ? 0.84f : 0.55f, 1);
        if (on) {
            float dw = rt_overlay_text_width(menu_date[a], 0.48f * k);
            rt_overlay_text(menu_date[a], px + pw - 40 * k - dw, ry + 14 * k, 0.48f * k, 0.55f, 0.75f, 0.55f, 1);
        }
    }
    if (total > MENU_ROWS) {   /* scroll bar */
        float trk = MENU_ROWS * rh, th = trk * MENU_ROWS / total, ty = ry0 + (trk - th) * menu_top / (total - MENU_ROWS);
        rt_overlay_rect(px + pw - 14 * k, ty, 4 * k, th, 0.4f, 0.4f, 0.46f, 1);
    }
    const char *hint = rt_active_pad && rt_pad_is_playstation(SDL_GetGamepadType(rt_active_pad))
                           ? "Up/Down  scroll      Circle / Esc  close" : "Up/Down  scroll      B / Esc  close";
    float hw = rt_overlay_text_width(hint, 0.5f * k);
    rt_overlay_text(hint, px + (pw - hw) / 2, py + ph - 38 * k, 0.5f * k, 0.6f, 0.6f, 0.66f, 1);
}

void rt_features_frame(int w, int h, float dt) {
    (void)dt;
    uint64_t now = SDL_GetTicksNS();
    for (int i = 0; i < n_toasts;) {                           /* expire toasts */
        if (now - toasts[i].start > 4000000000ull) { memmove(toasts + i, toasts + i + 1, sizeof toasts[0] * (size_t)(n_toasts - i - 1)); n_toasts--; }
        else i++;
    }
    int show_last = last_level_time >= 0 && now - last_level_shown < 4000000000ull;
    if (!timer_on && !n_toasts && !show_last && !menu_open) return;
    if (!rt_overlay_ready()) return;
    float k = h / 720.0f;
    if (k < 0.6f) k = 0.6f;
    rt_overlay_begin(w, h);
    if (menu_open) { draw_menu(w, h, k); rt_overlay_end(); return; }
    if (timer_on) {
        char a[64], b[64], line[160];
        double lt = (level_end ? level_end : game_clock) - level_start;
        fmt_time(lt, a, sizeof a);
        fmt_time(game_clock, b, sizeof b);
        float x = 16 * k, y = 90 * k;
        rt_overlay_rect(x - 8 * k, y - 6 * k, 300 * k, (*level_name ? 96 : 74) * k, 0, 0, 0, 0.45f);
        snprintf(line, sizeof line, "Level  %s", a);
        rt_overlay_text(line, x, y, 0.8f * k, level_end ? 0.5f : 1, 1, level_end ? 0.5f : 1, 1);
        snprintf(line, sizeof line, "Total  %s", b);
        rt_overlay_text(line, x, y + 30 * k, 0.8f * k, 1, 1, 1, 1);
        if (*level_name) rt_overlay_text(level_name, x, y + 62 * k, 0.55f * k, 0.85f, 0.9f, 1, 0.9f);
    }
    if (show_last && !timer_on) {
        char a[64], line[96];
        fmt_time(last_level_time, a, sizeof a);
        snprintf(line, sizeof line, "Level time %s", a);
        rt_overlay_text(line, 16 * k, 90 * k, 0.75f * k, 0.6f, 1, 0.6f, 1);
    }
    float stack_y = 100 * k;
    for (int i = 0; i < n_toasts; i++) {
        float age = (float)((now - toasts[i].start) / 1e9);
        float alpha = age < 0.25f ? age / 0.25f : age > 3.5f ? (4.0f - age) / 0.5f : 1;
        unsigned icon = achievement_texture(toasts[i].ach);
        float iw = icon ? 40 * k : 0;   /* room for the achievement's icon */
        int two = toasts[i].sub[0] != 0;   /* a second line: the achievement's description */
        float tw = rt_overlay_text_width(toasts[i].text, 0.7f * k);
        if (two) tw = SDL_max(tw, rt_overlay_text_width(toasts[i].sub, 0.55f * k));
        tw += 32 * k + iw;
        float th = (two ? 62 : 42) * k;
        /* below the game's HUD (top 90 px at 720p), stacked */
        float x = w - tw - 16 * k, y = stack_y + (age < 0.25f ? (age - 0.25f) * 80 * k : 0);
        stack_y += th + 10 * k;
        rt_overlay_rect(x, y, tw, th, 0.08f, 0.12f, 0.2f, 0.85f * alpha);
        rt_overlay_rect(x, y, 5 * k, th, 0.4f, 0.85f, 0.3f, alpha);
        if (icon) rt_overlay_quad(icon, x + 12 * k, y + (th - 34 * k) / 2, 34 * k, 34 * k, 0, 0, 1, 1, 1, 1, 1, alpha);
        rt_overlay_text(toasts[i].text, x + 18 * k + iw, y + 8 * k, 0.7f * k, 1, 1, 1, alpha);
        if (two) rt_overlay_text(toasts[i].sub, x + 18 * k + iw, y + 36 * k, 0.55f * k, 0.78f, 0.82f, 0.88f, alpha);
    }
    rt_overlay_end();
}

void rt_features_shutdown(void) { rt_discord_shutdown(); }
