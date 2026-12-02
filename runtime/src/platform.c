/* Platform layer: implementations of the game's Java callbacks (INativeResponder).
 * Unknown methods fall through to jni.c, which logs them and returns neutral defaults. */
#include "rt.h"

#include <SDL3/SDL.h>

#include <stdlib.h>
#include <string.h>

int rt_quit_requested;
int rt_skip_videos;   /* scripted test runs: frames advance faster than real time */

/* ---- calls back into the game, delivered at the start of the next frame ---- */

typedef struct { const char *entry; int64_t arg; } Pending;
static Pending pending[64];
static int n_pending;

static void defer(const char *entry, int64_t arg) {
    if (n_pending < 64) { pending[n_pending].entry = entry; pending[n_pending].arg = arg; n_pending++; }
}

/* Premium is always on: when the game asks the store about its products, the port
 * reports the Premium product as bought, the same way a Google Play purchase or restore would. */
static char premium_id[64];
static int premium_due;

static void premium_from_products(uint64_t products) {
    int n = rt_jni_array_len(products);
    for (int i = 0; i < n; i++) {
        const char *id = rt_jni_string(rt_jni_array_get(products, i));
        rt_log("platform: store product %s", id);
        if (!premium_id[0] && SDL_strcasestr(id, "premium")) SDL_strlcpy(premium_id, id, sizeof premium_id);
    }
    if (premium_id[0]) premium_due = 1;
}

void rt_platform_frame(uint64_t (*entry_of)(const char *)) {
    if (premium_due) {
        premium_due = 0;
        uint64_t r = rt_call(entry_of("NativeIapComplete"), 5, rt_jni_env(), 0ull, rt_jni_responder(),
                             rt_jni_new_string("bdr-premium"), rt_jni_new_string(premium_id));
        rt_log("platform: Premium (%s) unlocked (game returned %d)", premium_id, (int)r);
    }
    int n = n_pending;
    n_pending = 0;
    for (int i = 0; i < n; i++) {
        rt_log("platform: %s(%lld)", pending[i].entry, (long long)pending[i].arg);
        rt_call(entry_of(pending[i].entry), 4, rt_jni_env(), 0ull, rt_jni_responder(), (uint64_t)pending[i].arg);
    }
}

/* ---- dispatch ---- */

#define IS(n) (!strcmp(method, n))
#define S(i) rt_jni_string(args[i].j)

int rt_java_dispatch(const char *method, const char *sig, const RtJVal *args, RtJVal *ret) {
    (void)sig;
    ret->j = 0;
    /* audio */
    if (IS("loadSound")) { rt_audio_load_sound(S(0), S(1)); return 1; }
    if (IS("unloadSound")) { rt_audio_unload_sound(S(0)); return 1; }
    if (IS("playSound")) { ret->j = (uint64_t)rt_audio_play_sound(S(0), args[1].f, args[2].f, (int)args[3].j != 0); return 1; }
    if (IS("stopSound")) { rt_audio_stop_sound((int64_t)args[0].j); return 1; }
    if (IS("setSoundVolume")) { rt_audio_set_volume((int64_t)args[0].j, args[1].f); return 1; }
    if (IS("setSoundPitch")) { rt_audio_set_pitch((int64_t)args[0].j, args[1].f); return 1; }
    if (IS("getSoundPlaying")) { ret->j = (uint64_t)rt_audio_playing((int64_t)args[0].j); return 1; }
    if (IS("getSoundVolume")) { ret->f = rt_audio_get_volume((int64_t)args[0].j); return 1; }
    if (IS("getSoundPitch")) { ret->f = rt_audio_get_pitch((int64_t)args[0].j); return 1; }
    if (IS("playMusic")) {
        /* playMusic(path, int a, int b): the game passes a = -1 for its looping tracks */
        rt_log("platform: playMusic(%s, %d, %d)", S(0), (int)args[1].j, (int)args[2].j);
        rt_audio_play_music(S(0), (int)args[1].j < 0 || (int)args[1].j > 1);
        return 1;
    }
    if (IS("stopMusic")) { rt_audio_stop_music(); return 1; }
    if (IS("setMusicVolume")) { rt_audio_music_volume(args[0].f); return 1; }
    if (IS("setMusicEnabled")) { rt_audio_music_enabled((int)args[0].j != 0); return 1; }
    if (IS("getMusicSyncTime")) { ret->f = rt_audio_music_time(); return 1; }
    if (IS("playVoice")) { rt_audio_load_sound(S(0), S(0)); rt_audio_play_sound(S(0), 1.0f, 1.0f, 0); return 1; }

    /* video: played by video.c while the game waits on isPlayingVideo */
    if (IS("playVideo")) {
        if (rt_skip_videos) rt_log("platform: video %s skipped (test run)", S(0));
        else if (rt_overlay_ready()) rt_video_play(S(0));
        else rt_log("platform: video %s skipped (no renderer)", S(0));
        return 1;
    }
    if (IS("isPlayingVideo")) { ret->j = (uint64_t)rt_video_playing(); return 1; }

    /* network: the remote configuration download is not fetched */
    if (IS("startDownload")) { defer("NativeDownloadFailure", (int64_t)args[0].j); return 1; }

    /* store: there is none on PC. Premium is reported as owned (see premium_from_products); nothing else
     * can be bought. */
    if (IS("iapLoadProducts")) { premium_from_products(args[0].j); return 1; }
    if (IS("iapRestore")) { if (premium_id[0]) premium_due = 1; return 1; }
    if (IS("iapPurchase")) { rt_log("platform: store purchase of %s not available", S(0)); return 1; }
    if (IS("iapCanPurchase")) { ret->j = 0; return 1; }

    /* achievements: the game enables its trophy button only when "signed in" to Google Play, and the
     * button asks for Google Play's achievements screen; on PC that opens the port's own menu */
    if (IS("scoreIsLoggedIn")) { ret->j = 1; return 1; }
    if (IS("scoreCanLogInOut")) { ret->j = 0; return 1; }
    if (IS("showAchievementUi")) { rt_features_achievements_open(); return 1; }

    /* ads, analytics, cloud, scores, notifications, sharing: no-ops on PC */
    if (!strncmp(method, "ads", 3) || !strncmp(method, "analytics", 9) || !strncmp(method, "cloud", 5) ||
        !strncmp(method, "score", 5) || !strncmp(method, "notification", 12) || !strncmp(method, "brag", 4) ||
        IS("showAchievementUi") || IS("showScoreUi"))
        return 1;   /* booleans/ints default to 0, strings to "" (jni.c) */

    if (IS("canOpenUrl") || IS("isAppInstalled")) { ret->j = 0; return 1; }
    if (IS("openUrl") || IS("promptOpenURL")) { rt_log("platform: open URL %s not supported", S(0)); return 1; }
    if (IS("exitGame")) { rt_quit_requested = 1; return 1; }
    return 0;
}
