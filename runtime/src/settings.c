/* Settings shared by the launcher and the game (bdr_settings.ini next to the executable). */
#define UNICODE
#define _UNICODE
#include "rt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

static wchar_t ini[MAX_PATH];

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
};

void rt_settings_path(const wchar_t *path) { wcsncpy(ini, path, MAX_PATH - 1); }

static int geti(const wchar_t *sec, const wchar_t *key, int def) { return GetPrivateProfileIntW(sec, key, def, ini); }

static void gets_(const wchar_t *sec, const wchar_t *key, const char *def, char *out, int cap) {
    wchar_t wdef[64], w[256];
    MultiByteToWideChar(CP_UTF8, 0, def, -1, wdef, 64);
    GetPrivateProfileStringW(sec, key, wdef, w, 256, ini);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, NULL, NULL);
}

static void seti(const wchar_t *sec, const wchar_t *key, int v) {
    wchar_t s[32];
    swprintf(s, 32, L"%d", v);
    WritePrivateProfileStringW(sec, key, s, ini);
}

static void sets(const wchar_t *sec, const wchar_t *key, const char *v) {
    wchar_t w[256];
    MultiByteToWideChar(CP_UTF8, 0, v, -1, w, 256);
    WritePrivateProfileStringW(sec, key, w, ini);
}

RtSettings rt_settings_load(void) {
    RtSettings s;
    memset(&s, 0, sizeof s);
    s.width = geti(L"display", L"width", 1280);
    s.height = geti(L"display", L"height", 720);
    s.fullscreen = geti(L"display", L"fullscreen", 0);
    s.fullscreen_exclusive = geti(L"display", L"fullscreen_exclusive", 0);
    s.vsync = geti(L"display", L"vsync", 1);
    s.max_fps = geti(L"display", L"max_fps", 0);
    s.msaa = geti(L"display", L"msaa", 0);
    s.render_scale = geti(L"display", L"render_scale", 100);
    s.pixel_filter = geti(L"display", L"pixel_filter", 0);
    s.has_win_pos = geti(L"display", L"remember_position", 1) && geti(L"display", L"win_x", -100000) != -100000;
    s.win_x = geti(L"display", L"win_x", 0);
    s.win_y = geti(L"display", L"win_y", 0);
    gets_(L"display", L"renderer", "auto", s.renderer, sizeof s.renderer);
    if (strcmp(s.renderer, "native") && strcmp(s.renderer, "angle")) strcpy(s.renderer, "auto");
    s.volume = geti(L"audio", L"volume", 100);
    s.rumble = geti(L"controls", L"rumble", 1);
    s.hide_cursor = geti(L"controls", L"hide_cursor", 1);
    for (int a = 0; a < ACT_COUNT; a++) {
        wchar_t k[64];
        swprintf(k, 64, L"%hs_key", rt_actions[a].id);
        gets_(L"controls", k, rt_actions[a].key1, s.key1[a], sizeof s.key1[a]);
        swprintf(k, 64, L"%hs_key2", rt_actions[a].id);
        gets_(L"controls", k, rt_actions[a].key2, s.key2[a], sizeof s.key2[a]);
        swprintf(k, 64, L"%hs_pad", rt_actions[a].id);
        gets_(L"controls", k, rt_actions[a].pad, s.pad[a], sizeof s.pad[a]);
    }
    /* settings from before the Achievements action: View/Back was the screenshot button; it opens
     * Achievements now, so a screenshot binding still on it is cleared */
    {
        char probe[8];
        gets_(L"controls", L"achievements_pad", "\x01", probe, sizeof probe);
        if (probe[0] == '\x01' && !strcmp(s.pad[ACT_SCREENSHOT], "back")) s.pad[ACT_SCREENSHOT][0] = 0;
    }
    s.timer = geti(L"extras", L"timer", 0);
    s.backups = geti(L"extras", L"save_backups", 10);
    s.toasts = geti(L"extras", L"achievement_toasts", 1);
    gets_(L"extras", L"discord_client_id", "", s.discord_id, sizeof s.discord_id);
    if (s.render_scale < 25) s.render_scale = 25;
    if (s.render_scale > 200) s.render_scale = 200;
    if (s.volume < 0) s.volume = 0;
    if (s.volume > 100) s.volume = 100;
    return s;
}

void rt_settings_save(const RtSettings *s) {
    seti(L"display", L"width", s->width);
    seti(L"display", L"height", s->height);
    seti(L"display", L"fullscreen", s->fullscreen);
    seti(L"display", L"fullscreen_exclusive", s->fullscreen_exclusive);
    seti(L"display", L"vsync", s->vsync);
    seti(L"display", L"max_fps", s->max_fps);
    seti(L"display", L"msaa", s->msaa);
    seti(L"display", L"render_scale", s->render_scale);
    seti(L"display", L"pixel_filter", s->pixel_filter);
    sets(L"display", L"renderer", s->renderer);
    seti(L"audio", L"volume", s->volume);
    seti(L"controls", L"rumble", s->rumble);
    seti(L"controls", L"hide_cursor", s->hide_cursor);
    for (int a = 0; a < ACT_COUNT; a++) {
        wchar_t k[64];
        swprintf(k, 64, L"%hs_key", rt_actions[a].id); sets(L"controls", k, s->key1[a]);
        swprintf(k, 64, L"%hs_key2", rt_actions[a].id); sets(L"controls", k, s->key2[a]);
        swprintf(k, 64, L"%hs_pad", rt_actions[a].id); sets(L"controls", k, s->pad[a]);
    }
    seti(L"extras", L"timer", s->timer);
    seti(L"extras", L"save_backups", s->backups);
    seti(L"extras", L"achievement_toasts", s->toasts);
    sets(L"extras", L"discord_client_id", s->discord_id);
}

void rt_settings_save_window(int x, int y) {
    seti(L"display", L"win_x", x);
    seti(L"display", L"win_y", y);
}

void rt_settings_save_timer(int on) { seti(L"extras", L"timer", on); }

const char *rt_settings_renderer(void) {
    static RtSettings s;
    s = rt_settings_load();
    return s.renderer;
}
