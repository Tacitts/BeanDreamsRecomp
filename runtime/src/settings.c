/* Settings shared by the launcher and the game (bdr_settings.ini in the data folder, see os_data_dir).
 * A small INI reader/writer of its own, so the same file works on every system. */
#include "rt.h"
#include "os.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>

static char ini[OS_PATH];

const RtActionInfo rt_actions[ACT_COUNT] = {
    /* the first four: on a controller the game's own layout applies (d-pad/stick, A, B), see main.c */
    {"left",       "Move left / menu left",        "Left",   "A",  "dpleft"},
    {"right",      "Move right / menu right",      "Right",  "D",  "dpright"},
    {"tap",        "Select / start",               "Space",  "Return", "a"},
    {"back",       "Back / pause",                 "Escape", "Backspace", "b"},
    {"zoom",       "Zoom the world map in/out",    "Z",      "",   "y"},
    {"achievements", "Achievements",               "Tab",    "",   "back"},
    {"fullscreen", "Toggle fullscreen",            "F11",    "",   ""},
    {"screenshot", "Screenshot",                   "F12",    "",   ""},
    {"timer",      "Show/hide speedrun timer",     "F3",     "",   ""},
    /* the game's own restart, LB or X on a controller (fixed there), which the keyboard can't otherwise send */
    {"restart",    "Restart level",                "R",      "",   ""},
};

void rt_settings_path(const char *path) { snprintf(ini, sizeof ini, "%s", path); }

/* bdr_settings.ini in the data folder unless rt_settings_path chose another file */
static const char *ini_path(void) {
    if (!ini[0]) os_join(ini, sizeof ini, os_data_dir(), "bdr_settings.ini", NULL);
    return ini;
}

/* ------------------------------------------------------------ INI file */

/* Find `key` in `[section]`; returns a pointer to the value text in `text` (up to the line end) or NULL.
 * Section and key names are matched without regard to case, as Windows' profile functions did. */
static const char *ini_find(const char *text, const char *sec, const char *key, const char **line_start,
                            const char **sec_end) {
    const char *p = text;
    int in_sec = 0;
    if (sec_end) *sec_end = NULL;
    while (*p) {
        const char *ls = p, *le = strchr(p, '\n');
        if (!le) le = p + strlen(p);
        const char *s = ls;
        while (s < le && (*s == ' ' || *s == '\t')) s++;
        if (*s == '[') {
            if (in_sec && sec_end && !*sec_end) *sec_end = ls;
            const char *e = memchr(s, ']', (size_t)(le - s));
            in_sec = e && (size_t)(e - s - 1) == strlen(sec) && !SDL_strncasecmp(s + 1, sec, strlen(sec));
        } else if (in_sec) {
            const char *eq = memchr(s, '=', (size_t)(le - s));
            if (eq) {
                const char *ke = eq;
                while (ke > s && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
                if ((size_t)(ke - s) == strlen(key) && !SDL_strncasecmp(s, key, strlen(key))) {
                    if (line_start) *line_start = ls;
                    eq++;
                    while (*eq == ' ' || *eq == '\t') eq++;
                    return eq;
                }
            }
        }
        p = *le ? le + 1 : le;
    }
    if (in_sec && sec_end && !*sec_end) *sec_end = p;
    return NULL;
}

void rt_settings_get_string(const char *sec, const char *key, const char *def, char *out, size_t cap) {
    char *text = os_read_file(ini_path(), NULL);
    const char *v = text ? ini_find(text, sec, key, NULL, NULL) : NULL;
    if (!v) { snprintf(out, cap, "%s", def); free(text); return; }
    size_t n = strcspn(v, "\r\n");
    while (n && (v[n - 1] == ' ' || v[n - 1] == '\t')) n--;
    if (n >= cap) n = cap - 1;
    memcpy(out, v, n);
    out[n] = 0;
    free(text);
}

int rt_settings_get_int(const char *sec, const char *key, int def) {
    char s[32];
    rt_settings_get_string(sec, key, "", s, sizeof s);
    if (!s[0]) return def;
    char *end;
    long v = strtol(s, &end, 10);
    return end == s ? def : (int)v;
}

/* value NULL removes the key */
void rt_settings_set_string(const char *sec, const char *key, const char *value) {
    char *text = os_read_file(ini_path(), NULL);
    if (!text) text = calloc(1, 1);
    const char *ls = NULL, *sec_end = NULL;
    const char *v = ini_find(text, sec, key, &ls, &sec_end);
    size_t cap = strlen(text) + strlen(sec) + strlen(key) + (value ? strlen(value) : 0) + 64;
    char *out = malloc(cap);
    if (v) {   /* replace (or remove) the existing line */
        const char *le = strchr(v, '\n');
        le = le ? le + 1 : v + strlen(v);
        size_t pre = (size_t)(ls - text);
        int n = value ? snprintf(out, cap, "%.*s%s=%s\n%s", (int)pre, text, key, value, le)
                      : snprintf(out, cap, "%.*s%s", (int)pre, text, le);
        (void)n;
    } else if (!value) {
        free(out); free(text); return;
    } else if (sec_end) {   /* add at the end of the section */
        size_t pre = (size_t)(sec_end - text);
        int nl = pre && text[pre - 1] != '\n';
        snprintf(out, cap, "%.*s%s%s=%s\n%s", (int)pre, text, nl ? "\n" : "", key, value, sec_end);
    } else {               /* a new section at the end */
        size_t n = strlen(text);
        snprintf(out, cap, "%s%s[%s]\n%s=%s\n", text, n && text[n - 1] != '\n' ? "\n" : "", sec, key, value);
    }
    os_write_file(ini_path(), out, strlen(out));
    free(out);
    free(text);
}

void rt_settings_set_int(const char *sec, const char *key, int v) {
    char s[32];
    snprintf(s, sizeof s, "%d", v);
    rt_settings_set_string(sec, key, s);
}

/* ------------------------------------------------------------ the settings */

static int geti(const char *sec, const char *key, int def) { return rt_settings_get_int(sec, key, def); }
static void gets_(const char *sec, const char *key, const char *def, char *out, int cap) {
    rt_settings_get_string(sec, key, def, out, (size_t)cap);
}
static void seti(const char *sec, const char *key, int v) { rt_settings_set_int(sec, key, v); }
static void sets(const char *sec, const char *key, const char *v) { rt_settings_set_string(sec, key, v); }

RtSettings rt_settings_load(void) {
    RtSettings s;
    memset(&s, 0, sizeof s);
    s.width = geti("display", "width", 1280);
    s.height = geti("display", "height", 720);
    s.fullscreen = geti("display", "fullscreen", 0);
    s.fullscreen_exclusive = geti("display", "fullscreen_exclusive", 0);
    s.vsync = geti("display", "vsync", 1);
    s.max_fps = geti("display", "max_fps", 0);
    s.msaa = geti("display", "msaa", 0);
    s.render_scale = geti("display", "render_scale", 100);
    s.pixel_filter = geti("display", "pixel_filter", 0);
    s.has_win_pos = geti("display", "remember_position", 1) && geti("display", "win_x", -100000) != -100000;
    s.win_x = geti("display", "win_x", 0);
    s.win_y = geti("display", "win_y", 0);
    gets_("display", "renderer", "auto", s.renderer, sizeof s.renderer);
    if (strcmp(s.renderer, "native") && strcmp(s.renderer, "angle")) strcpy(s.renderer, "auto");
    s.volume = geti("audio", "volume", 100);
    s.rumble = geti("controls", "rumble", 1);
    s.hide_cursor = geti("controls", "hide_cursor", 1);
    for (int a = 0; a < ACT_COUNT; a++) {
        char k[64];
        snprintf(k, sizeof k, "%s_key", rt_actions[a].id);
        gets_("controls", k, rt_actions[a].key1, s.key1[a], sizeof s.key1[a]);
        snprintf(k, sizeof k, "%s_key2", rt_actions[a].id);
        gets_("controls", k, rt_actions[a].key2, s.key2[a], sizeof s.key2[a]);
        snprintf(k, sizeof k, "%s_pad", rt_actions[a].id);
        gets_("controls", k, rt_actions[a].pad, s.pad[a], sizeof s.pad[a]);
    }
    /* settings from before the Achievements action: View/Back was the screenshot button; it opens
     * Achievements now, so a screenshot binding still on it is cleared */
    {
        char probe[8];
        gets_("controls", "achievements_pad", "\x01", probe, sizeof probe);
        if (probe[0] == '\x01' && !strcmp(s.pad[ACT_SCREENSHOT], "back")) s.pad[ACT_SCREENSHOT][0] = 0;
    }
    s.timer = geti("extras", "timer", 0);
    s.backups = geti("extras", "save_backups", 10);
    s.toasts = geti("extras", "achievement_toasts", 1);
    s.skip_launcher = geti("launcher", "skip", 0);
    gets_("extras", "discord_client_id", "", s.discord_id, sizeof s.discord_id);
    if (s.render_scale < 25) s.render_scale = 25;
    if (s.render_scale > 200) s.render_scale = 200;
    if (s.volume < 0) s.volume = 0;
    if (s.volume > 100) s.volume = 100;
    return s;
}

void rt_settings_save(const RtSettings *s) {
    seti("display", "width", s->width);
    seti("display", "height", s->height);
    seti("display", "fullscreen", s->fullscreen);
    seti("display", "fullscreen_exclusive", s->fullscreen_exclusive);
    seti("display", "vsync", s->vsync);
    seti("display", "max_fps", s->max_fps);
    seti("display", "msaa", s->msaa);
    seti("display", "render_scale", s->render_scale);
    seti("display", "pixel_filter", s->pixel_filter);
    sets("display", "renderer", s->renderer);
    seti("audio", "volume", s->volume);
    seti("controls", "rumble", s->rumble);
    seti("controls", "hide_cursor", s->hide_cursor);
    for (int a = 0; a < ACT_COUNT; a++) {
        char k[64];
        snprintf(k, sizeof k, "%s_key", rt_actions[a].id); sets("controls", k, s->key1[a]);
        snprintf(k, sizeof k, "%s_key2", rt_actions[a].id); sets("controls", k, s->key2[a]);
        snprintf(k, sizeof k, "%s_pad", rt_actions[a].id); sets("controls", k, s->pad[a]);
    }
    seti("extras", "timer", s->timer);
    seti("extras", "save_backups", s->backups);
    seti("extras", "achievement_toasts", s->toasts);
    seti("launcher", "skip", s->skip_launcher);
    sets("extras", "discord_client_id", s->discord_id);
}

void rt_settings_save_window(int x, int y) {
    seti("display", "win_x", x);
    seti("display", "win_y", y);
}

void rt_settings_save_timer(int on) { seti("extras", "timer", on); }

const char *rt_settings_renderer(void) {
    static RtSettings s;
    s = rt_settings_load();
    return s.renderer;
}
