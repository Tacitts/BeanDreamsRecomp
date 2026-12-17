/* Dear ImGui settings overlay & start screen for Bean Dreams Recomp.
 *
 * Follows the Peggle2Recomp Dear ImGui overlay layout and behavior:
 * - Start screen (rt_settings_overlay_boot): runs inside the single game window before loading
 *   the game, over the captured title art (game/cache/launcher_title.png). Offers APK install
 *   (file picker or drag-and-drop) with inline progress when the game is not yet installed.
 * - In-game F1 overlay: opens over the live game frame. While open, the game receives no input
 *   and the cursor is shown. Live settings apply on close; restart-only settings are labeled.
 * - Background update check shows a non-intrusive corner toast when a newer release is found.
 */
#include "settings_overlay.h"
#include "rt.h"
#include "os.h"
#include "version.h"

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_opengl3.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern "C" {
extern const unsigned char rt_font_semibold[];
extern const size_t rt_font_semibold_size;
extern const unsigned char rt_font_bold[];
extern const size_t rt_font_bold_size;
}

namespace {

bool g_ready = false;
SDL_Window *g_win = nullptr;
float g_fontScale = 0.0f;
ImFont *g_titleFont = nullptr;

bool g_open = false;
bool g_closed = false;
bool g_quitRequested = false;
bool g_restartRequested = false;
bool g_bootMode = false;

RtSettings g_S{};

/* Key / gamepad capture state */
int g_capAction = -1;
int g_capSlot = 0;   /* 0 = key1, 1 = key2, 2 = pad */

/* Shared worker state (heap-owned via shared_ptr so detached network/install workers
 * can never touch destroyed static globals if the user quits mid-operation). */
struct WorkerState {
    std::mutex installLock;
    std::atomic<bool> installing{false};
    int installPct = 0;
    std::string installMsg;
    std::string installErr;
    bool installDoneFlag = false;
    int installDoneCode = 0;

    std::mutex updateLock;
    RtUpdate update{};
    std::atomic<bool> updateChecking{false};
    std::atomic<bool> updateApplying{false};
    int updatePct = 0;
    std::string updateErr;
    bool updateApplied = false;
    bool updateToastActive = false;
    Uint64 updateToastStart = 0;

    std::atomic<bool> grabbing{false};
    std::atomic<bool> artNeedsReload{false};
    volatile long grabCancel = 0;
};

std::shared_ptr<WorkerState> g_w = std::make_shared<WorkerState>();
constexpr Uint64 kUpdateToastMs = 7000;

/* Modal message */
std::mutex g_modalLock;
std::string g_modalTitle, g_modalText;
bool g_modalOpen = false;

/* Title art texture */
unsigned g_artTex = 0;
int g_artW = 0, g_artH = 0;

/* Achievement icons & earned state */
std::vector<unsigned> g_achTex;
std::vector<bool> g_achEarned;
bool g_achLoaded = false;

/* Save backups list */
char g_backups[64][64];
int g_backupCount = 0;
std::string g_restoreConfirm;
std::string g_statusBanner;
bool g_confirmReset = false;

void ShowModal(const char *title, const char *text) {
    std::lock_guard<std::mutex> lk(g_modalLock);
    g_modalTitle = title ? title : "Bean Dreams Recomp";
    g_modalText = text ? text : "";
    g_modalOpen = true;
}

bool Combo(const char *label, int *value, const std::initializer_list<std::pair<const char *, int>> &items) {
    const char *current = "?";
    for (auto &[name, v] : items) if (v == *value) current = name;
    bool changed = false;
    if (ImGui::BeginCombo(label, current)) {
        for (auto &[name, v] : items)
            if (ImGui::Selectable(name, v == *value)) { *value = v; changed = true; }
        ImGui::EndCombo();
    }
    return changed;
}

void Hint(const char *text) {
    ImGui::Indent();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", text);
    ImGui::PopTextWrapPos();
    ImGui::Unindent();
}

void RestartNote(bool alwaysShow = false) {
    if (g_bootMode && !alwaysShow) return;
    ImGui::SameLine();
    ImGui::TextDisabled("(takes effect on next launch)");
}

void BuildFonts(float scale) {
    ImGuiIO &io = ImGui::GetIO();
    io.Fonts->Clear();
    ImFontConfig cfg;
    cfg.FontDataOwnedByAtlas = false;
    cfg.OversampleH = 2;
    cfg.OversampleV = 2;
    io.Fonts->AddFontFromMemoryTTF((void *)rt_font_semibold, (int)rt_font_semibold_size, 17.0f * scale, &cfg);
    g_titleFont = io.Fonts->AddFontFromMemoryTTF((void *)rt_font_bold, (int)rt_font_bold_size, 22.0f * scale, &cfg);

    ImGui::GetStyle() = ImGuiStyle();
    ImGui::StyleColorsDark();
    ImGuiStyle &st = ImGui::GetStyle();
    st.WindowRounding = 8.0f;
    st.ChildRounding = 6.0f;
    st.FrameRounding = 5.0f;
    st.PopupRounding = 6.0f;
    st.ScrollbarRounding = 6.0f;
    st.GrabRounding = 4.0f;
    st.TabRounding = 5.0f;
    st.WindowBorderSize = 1.0f;
    st.ChildBorderSize = 1.0f;
    st.FrameBorderSize = 0.0f;
    st.PopupBorderSize = 1.0f;
    st.WindowPadding = ImVec2(18, 16);
    st.FramePadding = ImVec2(10, 6);
    st.ItemSpacing = ImVec2(10, 8);
    st.ItemInnerSpacing = ImVec2(8, 5);
    st.ScrollbarSize = 11.0f;

    /* Clean neutral dark charcoal palette with one restrained blue accent (matching Peggle2Recomp) */
    ImVec4 *c = st.Colors;
    c[ImGuiCol_Text]                 = ImVec4(0.93f, 0.94f, 0.96f, 1.00f);
    c[ImGuiCol_TextDisabled]         = ImVec4(0.56f, 0.59f, 0.65f, 1.00f);
    c[ImGuiCol_WindowBg]             = ImVec4(0.09f, 0.10f, 0.12f, 0.95f);
    c[ImGuiCol_ChildBg]              = ImVec4(0.11f, 0.12f, 0.14f, 0.65f);
    c[ImGuiCol_PopupBg]              = ImVec4(0.11f, 0.12f, 0.14f, 0.98f);
    c[ImGuiCol_Border]               = ImVec4(1.00f, 1.00f, 1.00f, 0.11f);
    c[ImGuiCol_BorderShadow]         = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    c[ImGuiCol_FrameBg]              = ImVec4(0.16f, 0.17f, 0.20f, 1.00f);
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.21f, 0.23f, 0.27f, 1.00f);
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.25f, 0.28f, 0.33f, 1.00f);
    c[ImGuiCol_TitleBg]              = ImVec4(0.09f, 0.10f, 0.12f, 1.00f);
    c[ImGuiCol_TitleBgActive]        = ImVec4(0.09f, 0.10f, 0.12f, 1.00f);
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.30f, 0.32f, 0.37f, 0.70f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.40f, 0.43f, 0.49f, 0.85f);
    c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.50f, 0.54f, 0.62f, 1.00f);
    c[ImGuiCol_CheckMark]            = ImVec4(0.35f, 0.64f, 0.98f, 1.00f);
    c[ImGuiCol_SliderGrab]           = ImVec4(0.35f, 0.64f, 0.98f, 0.90f);
    c[ImGuiCol_SliderGrabActive]     = ImVec4(0.46f, 0.72f, 1.00f, 1.00f);
    c[ImGuiCol_Button]               = ImVec4(0.18f, 0.20f, 0.24f, 1.00f);
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.24f, 0.27f, 0.32f, 1.00f);
    c[ImGuiCol_ButtonActive]         = ImVec4(0.28f, 0.32f, 0.38f, 1.00f);
    c[ImGuiCol_Header]               = ImVec4(0.22f, 0.38f, 0.62f, 0.65f);
    c[ImGuiCol_HeaderHovered]        = ImVec4(0.26f, 0.46f, 0.74f, 0.85f);
    c[ImGuiCol_HeaderActive]         = ImVec4(0.30f, 0.52f, 0.84f, 1.00f);
    c[ImGuiCol_Separator]            = ImVec4(1.00f, 1.00f, 1.00f, 0.10f);
    c[ImGuiCol_SeparatorHovered]     = ImVec4(1.00f, 1.00f, 1.00f, 0.22f);
    c[ImGuiCol_Tab]                  = ImVec4(0.13f, 0.14f, 0.17f, 1.00f);
    c[ImGuiCol_TabHovered]           = ImVec4(0.22f, 0.25f, 0.30f, 1.00f);
    c[ImGuiCol_TabSelected]          = ImVec4(0.20f, 0.36f, 0.58f, 1.00f);
    c[ImGuiCol_TabSelectedOverline]  = ImVec4(0.35f, 0.64f, 0.98f, 1.00f);
    c[ImGuiCol_PlotHistogram]        = ImVec4(0.35f, 0.64f, 0.98f, 1.00f);
    c[ImGuiCol_TableHeaderBg]        = ImVec4(0.14f, 0.15f, 0.18f, 1.00f);
    c[ImGuiCol_TableBorderStrong]    = ImVec4(1.00f, 1.00f, 1.00f, 0.12f);
    c[ImGuiCol_TableBorderLight]     = ImVec4(1.00f, 1.00f, 1.00f, 0.06f);
    c[ImGuiCol_TableRowBg]           = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    c[ImGuiCol_TableRowBgAlt]        = ImVec4(1.00f, 1.00f, 1.00f, 0.03f);

    st.ScaleAllSizes(scale);
    ImGui_ImplOpenGL3_DestroyFontsTexture();
    ImGui_ImplOpenGL3_CreateFontsTexture();
    g_fontScale = scale;
}

void EnsureScale(int logical_h) {
    float scale = std::clamp((float)logical_h / 720.0f, 0.85f, 1.8f);
    if (std::fabs(scale - g_fontScale) > 0.08f) BuildFonts(scale);
}

/* Convert BGRA (RtImage32) to RGBA and upload as GL texture */
unsigned UploadImage(const RtImage32 *img) {
    if (!img || !img->px || img->w <= 0 || img->h <= 0) return 0;
    std::vector<uint8_t> rgba((size_t)img->w * img->h * 4);
    for (int i = 0; i < img->w * img->h; i++) {
        rgba[i * 4 + 0] = img->px[i * 4 + 2];
        rgba[i * 4 + 1] = img->px[i * 4 + 1];
        rgba[i * 4 + 2] = img->px[i * 4 + 0];
        rgba[i * 4 + 3] = img->px[i * 4 + 3];
    }
    return rt_overlay_texture(img->w, img->h, rgba.data(), 0);
}

void LoadTitleArt() {
    if (g_artTex) { rt_overlay_texture_free(g_artTex); g_artTex = 0; g_artW = g_artH = 0; }
    char p[OS_PATH];
    os_join(p, sizeof p, os_game_dir(), "cache", "launcher_title.png", NULL);
    RtImage32 *img = rt_image_load(p);
    if (img) {
        g_artTex = UploadImage(img);
        g_artW = img->w;
        g_artH = img->h;
        rt_image_free(img);
    }
}

void StartTitleGrab() {
    if (!rt_game_installed() || rt_game_needs_rebuild()) return;
    char p[OS_PATH];
    os_join(p, sizeof p, os_game_dir(), "cache", "launcher_title.png", NULL);
    if (os_exists(p)) return;
    bool expected = false;
    if (!g_w->grabbing.compare_exchange_strong(expected, true)) return;
    g_w->grabCancel = 0;
    auto st = g_w;
    std::thread([st]() {
        const char *argv[] = {os_exe_path(), "--grab-title", NULL};
        for (int attempt = 0; attempt < 2 && !st->grabCancel; attempt++) {
            int code = os_run(argv, os_exe_dir(), NULL, NULL, &st->grabCancel);
            if (code != 3) break;
        }
        st->grabbing = false;
        st->artNeedsReload = true;
    }).detach();
}

void LoadAchievements() {
    int count = 0;
    const RtAchievement *list = rt_achievements(&count);
    if (!g_achLoaded) {
        g_achTex.assign(count, 0);
        for (int i = 0; i < count; i++) {
            RtImage32 *img = rt_achievement_icon(list[i].id);
            if (img) { g_achTex[i] = UploadImage(img); rt_image_free(img); }
        }
        g_achLoaded = true;
    }
    g_achEarned.assign(count, false);
    char p[OS_PATH];
    os_join(p, sizeof p, os_game_dir(), "achievements.txt", NULL);
    char *txt = os_read_file(p, NULL);
    if (txt) {
        for (int i = 0; i < count; i++) {
            if (strstr(txt, list[i].id)) g_achEarned[i] = true;
        }
        free(txt);
    }
}

void RefreshBackups() {
    g_backupCount = rt_saves_list(g_backups, 64);
}

void StartInstallFrom(const std::string &apkPath) {
    if (g_w->installing.exchange(true)) return;
    {
        std::lock_guard<std::mutex> lk(g_w->installLock);
        g_w->installPct = 0;
        g_w->installMsg = "Starting installation...";
        g_w->installErr.clear();
        g_w->installDoneFlag = false;
    }
    auto st = g_w;
    std::thread([st, apkPath]() {
        char err[512] = "";
        auto prog = [](int pct, const char *msg, void *ctx) {
            auto *s = static_cast<WorkerState *>(ctx);
            std::lock_guard<std::mutex> lk(s->installLock);
            s->installPct = pct;
            s->installMsg = msg ? msg : "";
        };
        int code = rt_install_apk(apkPath.c_str(), prog, st.get(), err, sizeof err);
        {
            std::lock_guard<std::mutex> lk(st->installLock);
            st->installDoneCode = code;
            st->installErr = err;
            st->installDoneFlag = true;
        }
        st->installing = false;
    }).detach();
}

void SDLCALL OnApkPicked(void *, const char *const *filelist, int) {
    if (filelist && filelist[0] && filelist[0][0]) {
        StartInstallFrom(filelist[0]);
    }
}

void PickApkDialog() {
    static const SDL_DialogFileFilter filters[] = {
        {"Android APK", "apk"},
        {"All files", "*"},
    };
    SDL_ShowOpenFileDialog(OnApkPicked, nullptr, g_win, filters, 2, nullptr, false);
}

void StartUpdateCheck(bool showToast) {
    if (g_w->updateChecking.exchange(true)) return;
    auto st = g_w;
    std::thread([st, showToast]() {
        RtUpdate u{};
        rt_update_check(&u);
        {
            std::lock_guard<std::mutex> lk(st->updateLock);
            st->update = u;
            if (showToast && u.state == RT_UPDATE_AVAILABLE) {
                st->updateToastActive = true;
                st->updateToastStart = SDL_GetTicks();
            }
        }
        st->updateChecking = false;
    }).detach();
}

void StartUpdateApply() {
    if (g_w->updateApplying.exchange(true)) return;
    RtUpdate uCopy{};
    {
        std::lock_guard<std::mutex> lk(g_w->updateLock);
        uCopy = g_w->update;
        g_w->updatePct = 0;
        g_w->updateErr.clear();
    }
    auto st = g_w;
    std::thread([st, uCopy]() {
        char err[512] = "";
        auto prog = [](int pct, void *ctx) {
            auto *s = static_cast<WorkerState *>(ctx);
            std::lock_guard<std::mutex> lk(s->updateLock);
            s->updatePct = pct;
        };
        int ok = rt_update_download_and_apply(&uCopy, prog, st.get(), err, sizeof err);
        {
            std::lock_guard<std::mutex> lk(st->updateLock);
            if (ok) st->updateApplied = true;
            else st->updateErr = err;
        }
        st->updateApplying = false;
    }).detach();
}

void ResetAllSettings() {
    RtSettings d{};
    d.width = 1280; d.height = 720; d.vsync = 1; d.render_scale = 100;
    snprintf(d.renderer, sizeof d.renderer, "auto");
    d.volume = 100; d.rumble = 1; d.hide_cursor = 1;
    d.backups = 10; d.toasts = 1;
    for (int a = 0; a < ACT_COUNT; a++) {
        snprintf(d.key1[a], sizeof d.key1[a], "%s", rt_actions[a].key1);
        snprintf(d.key2[a], sizeof d.key2[a], "%s", rt_actions[a].key2);
        snprintf(d.pad[a], sizeof d.pad[a], "%s", rt_actions[a].pad);
    }
    g_S = d;
    rt_settings_save(&g_S);
}

/* ------------------------------------------------------------ tabs */

void DrawDisplayTab() {
    float comboW = ImGui::GetFontSize() * 13.0f;

    ImGui::SeparatorText("Window");
    static const struct { const char *label; int w, h; } kRes[] = {
        {"1280 x 720 (16:9)", 1280, 720},
        {"1600 x 900 (16:9)", 1600, 900},
        {"1920 x 1080 (16:9)", 1920, 1080},
        {"2560 x 1440 (16:9)", 2560, 1440},
        {"2560 x 1080 (21:9)", 2560, 1080},
        {"3440 x 1440 (21:9)", 3440, 1440},
        {"3840 x 1080 (32:9)", 3840, 1080},
        {"3840 x 2160 (4K)", 3840, 2160},
    };
    int curRes = -1;
    for (int i = 0; i < (int)(sizeof(kRes) / sizeof(kRes[0])); i++)
        if (g_S.width == kRes[i].w && g_S.height == kRes[i].h) curRes = i;
    char customLabel[64];
    snprintf(customLabel, sizeof customLabel, "%d x %d", g_S.width, g_S.height);
    ImGui::SetNextItemWidth(comboW);
    if (ImGui::BeginCombo("Window size", curRes >= 0 ? kRes[curRes].label : customLabel)) {
        for (int i = 0; i < (int)(sizeof(kRes) / sizeof(kRes[0])); i++) {
            if (ImGui::Selectable(kRes[i].label, i == curRes)) {
                g_S.width = kRes[i].w;
                g_S.height = kRes[i].h;
            }
        }
        ImGui::EndCombo();
    }

    bool fs = g_S.fullscreen != 0;
    if (ImGui::Checkbox("Fullscreen (F11)", &fs)) g_S.fullscreen = fs ? 1 : 0;
    ImGui::BeginDisabled(!fs);
    bool fsEx = g_S.fullscreen_exclusive != 0;
    if (ImGui::Checkbox("Exclusive fullscreen", &fsEx)) g_S.fullscreen_exclusive = fsEx ? 1 : 0;
    ImGui::EndDisabled();
    bool vs = g_S.vsync != 0;
    if (ImGui::Checkbox("VSync", &vs)) g_S.vsync = vs ? 1 : 0;

    ImGui::SeparatorText("Graphics");
    ImGui::SetNextItemWidth(comboW);
    Combo("Render scale", &g_S.render_scale, {
        {"50%", 50}, {"75%", 75}, {"100% (native)", 100},
        {"125%", 125}, {"150%", 150}, {"200% (supersampled)", 200}
    });
    bool pf = g_S.pixel_filter != 0;
    if (ImGui::Checkbox("Crisp-pixel filtering", &pf)) g_S.pixel_filter = pf ? 1 : 0;

    ImGui::SetNextItemWidth(comboW);
    Combo("Anti-aliasing (MSAA)", &g_S.msaa, {{"Off", 0}, {"2x", 2}, {"4x", 4}});
    RestartNote(true);

#ifdef _WIN32
    static const std::pair<const char *, const char *> kRenderers[] = {
        {"Auto (Native, then ANGLE)", "auto"},
        {"Native OpenGL ES", "native"},
        {"ANGLE (Direct3D 11)", "angle"},
    };
    const char *curRen = kRenderers[0].first;
    for (auto &[label, val] : kRenderers) if (!strcmp(g_S.renderer, val)) curRen = label;
    ImGui::SetNextItemWidth(comboW);
    if (ImGui::BeginCombo("Renderer", curRen)) {
        for (auto &[label, val] : kRenderers)
            if (ImGui::Selectable(label, !strcmp(g_S.renderer, val)))
                snprintf(g_S.renderer, sizeof g_S.renderer, "%s", val);
        ImGui::EndCombo();
    }
    RestartNote(true);
#endif
}

void DrawAudioExtrasTab() {
    float fieldW = ImGui::GetFontSize() * 12.0f;

    ImGui::SeparatorText("Audio");
    ImGui::SetNextItemWidth(fieldW);
    ImGui::SliderInt("Master volume", &g_S.volume, 0, 100, "%d%%");

    ImGui::SeparatorText("Controller & Pointer");
    bool rumble = g_S.rumble != 0;
    if (ImGui::Checkbox("Controller rumble", &rumble)) g_S.rumble = rumble ? 1 : 0;
    bool hideCur = g_S.hide_cursor != 0;
    if (ImGui::Checkbox("Hide mouse cursor while playing", &hideCur)) g_S.hide_cursor = hideCur ? 1 : 0;

    ImGui::SeparatorText("Gameplay & Extras");
    bool timer = g_S.timer != 0;
    if (ImGui::Checkbox("Speedrun timer (F3)", &timer)) g_S.timer = timer ? 1 : 0;
    bool toasts = g_S.toasts != 0;
    if (ImGui::Checkbox("Achievement pop-ups", &toasts)) g_S.toasts = toasts ? 1 : 0;
    ImGui::SetNextItemWidth(fieldW);
    Combo("Save backups to keep", &g_S.backups, {
        {"Off", 0}, {"5", 5}, {"10", 10}, {"20", 20}, {"30", 30}
    });

    ImGui::SeparatorText("Discord Rich Presence");
    ImGui::SetNextItemWidth(fieldW);
    ImGui::InputText("Application ID", g_S.discord_id, sizeof g_S.discord_id);
    RestartNote();
    Hint("Optional: enter your own Discord application ID to show \"Now playing\" status.");
}

void DrawControlsTab() {
    ImGui::SeparatorText("Keyboard & Gamepad");
    Hint(g_capAction >= 0
         ? "Press a key or gamepad button for the highlighted control. Esc cancels, Delete clears it."
         : "Click a binding to change it. Right-click a binding to clear it.");

    float tableH = ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() - 4.0f;
    if (ImGui::BeginTable("controls_tbl", 4,
                          ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                          ImVec2(0, std::max(140.0f, tableH)))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch, 1.5f);
        ImGui::TableSetupColumn("Key 1", ImGuiTableColumnFlags_WidthStretch, 0.7f);
        ImGui::TableSetupColumn("Key 2", ImGuiTableColumnFlags_WidthStretch, 0.7f);
        ImGui::TableSetupColumn("Gamepad", ImGuiTableColumnFlags_WidthStretch, 0.7f);
        ImGui::TableHeadersRow();

        static const int kOrder[ACT_COUNT] = {
            ACT_LEFT, ACT_RIGHT, ACT_TAP, ACT_BACK, ACT_RESTART,
            ACT_ZOOM, ACT_ACHIEVEMENTS, ACT_FULLSCREEN, ACT_SCREENSHOT, ACT_TIMER
        };
        for (int idx = 0; idx < ACT_COUNT; idx++) {
            int a = kOrder[idx];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(rt_actions[a].label);

            char *slots[3] = {g_S.key1[a], g_S.key2[a], g_S.pad[a]};
            for (int s = 0; s < 3; s++) {
                ImGui::TableNextColumn();
                ImGui::PushID(a * 4 + s);
                bool capturing = (g_capAction == a && g_capSlot == s);
                const char *lbl = capturing ? "..." : (slots[s][0] ? slots[s] : "-");
                if (capturing) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.45f, 0.10f, 1.0f));
                if (ImGui::Button(lbl, ImVec2(-FLT_MIN, 0))) {
                    g_capAction = a;
                    g_capSlot = s;
                }
                if (capturing) ImGui::PopStyleColor();
                if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                    slots[s][0] = 0;
                    if (capturing) g_capAction = -1;
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }

    if (ImGui::Button("Default controls")) {
        for (int a = 0; a < ACT_COUNT; a++) {
            snprintf(g_S.key1[a], sizeof g_S.key1[a], "%s", rt_actions[a].key1);
            snprintf(g_S.key2[a], sizeof g_S.key2[a], "%s", rt_actions[a].key2);
            snprintf(g_S.pad[a], sizeof g_S.pad[a], "%s", rt_actions[a].pad);
        }
        g_capAction = -1;
    }
}

void DrawSavesTab() {
    if (ImGui::Button("Back up now")) {
        rt_saves_backup(g_S.backups > 0 ? g_S.backups : 10);
        RefreshBackups();
        g_statusBanner = "Save backup created.";
    }
    ImGui::SameLine();
    if (ImGui::Button("Open saves folder")) {
        char p[OS_PATH];
        os_join(p, sizeof p, os_game_dir(), "save", NULL);
        os_mkdir(p);
        os_open_folder(p);
    }
    if (!g_statusBanner.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.55f, 0.88f, 0.62f, 1.0f), "%s", g_statusBanner.c_str());
    }
    ImGui::Spacing();

    if (g_backupCount == 0) {
        ImGui::TextDisabled("No save backups yet. A backup is created automatically each time you play.");
    } else if (ImGui::BeginTable("saves_tbl", 2,
                                 ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                                 ImVec2(0, 0))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Backup", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 6.0f);
        ImGui::TableHeadersRow();
        for (int i = 0; i < g_backupCount; i++) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(g_backups[i]);
            ImGui::TableNextColumn();
            ImGui::PushID(i);
            if (ImGui::Button("Restore", ImVec2(-FLT_MIN, 0))) g_restoreConfirm = g_backups[i];
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    if (!g_restoreConfirm.empty()) ImGui::OpenPopup("Restore save?");
    if (ImGui::BeginPopupModal("Restore save?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Restore backup \"%s\"?", g_restoreConfirm.c_str());
        ImGui::TextDisabled("Your current save will be replaced.");
        ImGui::Spacing();
        if (ImGui::Button("Restore", ImVec2(100, 0))) {
            if (rt_saves_restore(g_restoreConfirm.c_str())) g_statusBanner = "Save restored.";
            else g_statusBanner = "Could not restore save.";
            g_restoreConfirm.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(100, 0))) {
            g_restoreConfirm.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void DrawAchievementsTab() {
    int count = 0;
    const RtAchievement *list = rt_achievements(&count);
    int earned = 0;
    for (int i = 0; i < count && i < (int)g_achEarned.size(); i++)
        if (g_achEarned[i]) earned++;
    ImGui::Text("%d of %d unlocked", earned, count);
    ImGui::Spacing();

    float icon = ImGui::GetFontSize() * 2.1f;
    if (ImGui::BeginTable("ach_tbl", 3,
                          ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                          ImVec2(0, 0))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Achievement", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Description", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 5.0f);
        ImGui::TableHeadersRow();
        for (int i = 0; i < count; i++) {
            bool got = i < (int)g_achEarned.size() && g_achEarned[i];
            ImGui::TableNextRow(0, icon);
            ImGui::TableNextColumn();
            if (i < (int)g_achTex.size() && g_achTex[i]) {
                ImVec4 tint = got ? ImVec4(1, 1, 1, 1) : ImVec4(0.45f, 0.45f, 0.45f, 0.7f);
                ImGui::Image((ImTextureID)(intptr_t)g_achTex[i], ImVec2(icon, icon), ImVec2(0, 0), ImVec2(1, 1), tint);
                ImGui::SameLine();
            }
            if (got) ImGui::TextWrapped("%s", list[i].title);
            else {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::TextWrapped("%s", list[i].title);
                ImGui::PopStyleColor();
            }
            ImGui::TableNextColumn();
            ImGui::TextWrapped("%s", list[i].description);
            ImGui::TableNextColumn();
            if (got) ImGui::TextColored(ImVec4(0.55f, 0.88f, 0.62f, 1.0f), "Unlocked");
            else ImGui::TextDisabled("-");
        }
        ImGui::EndTable();
    }
}

void DrawAboutTab() {
    ImGui::TextUnformatted("Bean Dreams Recomp: an unofficial native PC port of Bean Dreams via static ARM64 recompilation.");
    Hint("Requires your own Bean Dreams 4.8 Android APK. Saves and settings stay on this PC.");
    ImGui::Text("Version %s", BDR_VER_STRING);
    ImGui::Spacing();

    /* Updates */
    RtUpdate u{};
    int pct = 0;
    std::string uerr;
    bool applied = false;
    {
        std::lock_guard<std::mutex> lk(g_w->updateLock);
        u = g_w->update;
        pct = g_w->updatePct;
        uerr = g_w->updateErr;
        applied = g_w->updateApplied;
    }

    ImGui::SeparatorText("Updates");
    if (applied) {
        ImGui::TextColored(ImVec4(0.55f, 0.88f, 0.62f, 1.0f), "Update installed! Restart to use the new version.");
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.17f, 0.52f, 0.24f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.64f, 0.30f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.14f, 0.44f, 0.20f, 1.0f));
        if (ImGui::Button("Restart now")) {
            rt_settings_save(&g_S);
            g_restartRequested = true;
        }
        ImGui::PopStyleColor(3);
    } else if (g_w->updateApplying.load()) {
        char lbl[48];
        snprintf(lbl, sizeof lbl, "Downloading update... %d%%", pct);
        ImGui::ProgressBar(pct / 100.0f, ImVec2(-FLT_MIN, 0), lbl);
    } else {
        ImGui::BeginDisabled(g_w->updateChecking.load());
        if (u.state == RT_UPDATE_AVAILABLE) {
#ifdef __APPLE__
            if (ImGui::Button("Open Releases page")) {
                SDL_OpenURL("https://github.com/Tacitts/BeanDreamsRecomp/releases/latest");
            }
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.55f, 0.88f, 0.62f, 1.0f), "Version %s is available (download the new macOS .zip).", u.latest);
#else
            if (ImGui::Button("Download & install update")) StartUpdateApply();
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.55f, 0.88f, 0.62f, 1.0f), "Version %s is available.", u.latest);
#endif
        } else {
            if (ImGui::Button(g_w->updateChecking.load() ? "Checking..." : "Check for updates")) StartUpdateCheck(false);
            if (!g_w->updateChecking.load()) {
                ImGui::SameLine();
                if (u.state == RT_UPDATE_CURRENT) ImGui::TextDisabled("Up to date.");
                else if (u.state == RT_UPDATE_ERROR) ImGui::TextDisabled("Could not check for updates.");
            }
        }
        ImGui::EndDisabled();
        if (!uerr.empty()) ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.40f, 1.0f), "%s", uerr.c_str());
    }

    ImGui::SeparatorText("Folders");
    if (ImGui::Button("Game folder")) {
        os_mkdir(os_game_dir());
        os_open_folder(os_game_dir());
    }
    ImGui::SameLine();
    if (ImGui::Button("Saves folder")) {
        char p[OS_PATH];
        os_join(p, sizeof p, os_game_dir(), "save", NULL);
        os_mkdir(p);
        os_open_folder(p);
    }

    ImGui::SeparatorText("Maintenance");
#ifndef __APPLE__
    {
#ifdef _WIN32
        const char *scBtn = "Create desktop shortcut";
        const char *scOk  = "Added \"Bean Dreams\" to your desktop.";
#else
        const char *scBtn = "Add to Applications menu";
        const char *scOk  = "Added \"Bean Dreams\" to your Applications menu.";
#endif
        if (ImGui::Button(scBtn)) {
            if (rt_make_shortcut(NULL)) ShowModal("Shortcut created", scOk);
            else ShowModal("Shortcut failed", "Could not create the shortcut.");
        }
        ImGui::SameLine();
    }
#endif
    if (ImGui::Button("Reset all settings")) g_confirmReset = true;

    if (g_confirmReset) { ImGui::OpenPopup("Reset all settings?"); g_confirmReset = false; }
    if (ImGui::BeginPopupModal("Reset all settings?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("Every setting goes back to its default, key bindings included.");
        ImGui::Spacing();
        if (ImGui::Button("Reset", ImVec2(100, 0))) { ResetAllSettings(); ImGui::CloseCurrentPopup(); }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(100, 0))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

/* ------------------------------------------------------------ start screen status bar */

void DrawInstallStatus() {
    bool installed = rt_game_installed() != 0;
    bool needsRebuild = installed && rt_game_needs_rebuild() != 0;
    bool busy = g_w->installing.load();

    if (busy) {
        int pct = 0;
        std::string msg;
        {
            std::lock_guard<std::mutex> lk(g_w->installLock);
            pct = g_w->installPct;
            msg = g_w->installMsg;
        }
        char lbl[128];
        snprintf(lbl, sizeof lbl, "%s (%d%%)", msg.empty() ? "Installing..." : msg.c_str(), pct);
        ImGui::ProgressBar(pct / 100.0f, ImVec2(-FLT_MIN, 0), lbl);
    } else {
        const char *btnLabel = needsRebuild ? "Rebuild now" : (installed ? "Reinstall from APK..." : "Install from APK...");
#if defined(_WIN32)
        const char *scLabel = "Desktop shortcut";
        const char *scOkMsg = "Added \"Bean Dreams\" to your desktop.";
#elif !defined(__APPLE__)
        const char *scLabel = "Applications shortcut";
        const char *scOkMsg = "Added \"Bean Dreams\" to your Applications menu.";
#endif
        float padX = ImGui::GetStyle().FramePadding.x * 2.0f + 6.0f * g_fontScale;
        float btnW = ImGui::CalcTextSize(btnLabel).x + padX;
#ifndef __APPLE__
        float scW = (installed && !needsRebuild) ? (ImGui::CalcTextSize(scLabel).x + padX) : 0.0f;
#else
        float scW = 0.0f;
#endif
        float totalRight = btnW + (scW > 0 ? scW + ImGui::GetStyle().ItemSpacing.x : 0.0f);

        ImGui::AlignTextToFramePadding();
        if (installed && !needsRebuild) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.88f, 0.62f, 1.0f));
            ImGui::TextUnformatted("Ready to play.");
        } else if (needsRebuild) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.78f, 0.42f, 1.0f));
            ImGui::TextUnformatted("This version needs to rebuild the game.");
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.78f, 0.42f, 1.0f));
            ImGui::TextUnformatted("Game files needed: install from your Bean Dreams APK.");
        }
        ImGui::PopStyleColor();

        ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 12.0f * g_fontScale,
                                 ImGui::GetContentRegionMax().x - totalRight));
#ifndef __APPLE__
        if (scW > 0) {
            if (ImGui::Button(scLabel, ImVec2(scW, 0))) {
                if (rt_make_shortcut(NULL)) ShowModal("Shortcut created", scOkMsg);
                else ShowModal("Shortcut failed", "Could not create the shortcut.");
            }
            ImGui::SameLine();
        }
#endif
        if (ImGui::Button(btnLabel, ImVec2(btnW, 0))) {
            if (needsRebuild) {
                char apk[OS_PATH];
                os_join(apk, sizeof apk, os_game_dir(), "bean-dreams.apk", NULL);
                if (os_exists(apk)) StartInstallFrom(apk);
                else PickApkDialog();
            } else {
                PickApkDialog();
            }
        }
        if (!installed) {
            Hint("Choose your Bean Dreams 4.8 Android APK, or drop it onto this window.");
        }
    }
    ImGui::Spacing();
}

/* ------------------------------------------------------------ backdrop, toast, modal, main panel */

void DrawBackdrop(int win_w, int win_h) {
    ImDrawList *bg = ImGui::GetBackgroundDrawList();
    if (g_artTex && g_artW > 0 && g_artH > 0) {
        float sx = (float)win_w / (float)g_artW;
        float sy = (float)win_h / (float)g_artH;
        float s = std::max(sx, sy);
        float dw = g_artW * s, dh = g_artH * s;
        float x0 = (win_w - dw) * 0.5f, y0 = (win_h - dh) * 0.5f;
        bg->AddImage((ImTextureID)(intptr_t)g_artTex, ImVec2(x0, y0), ImVec2(x0 + dw, y0 + dh));
        bg->AddRectFilled(ImVec2(0, 0), ImVec2((float)win_w, (float)win_h), IM_COL32(0, 0, 0, 120));
    } else {
        bg->AddRectFilled(ImVec2(0, 0), ImVec2((float)win_w, (float)win_h), IM_COL32(13, 14, 17, 255));
    }
}

void DrawUpdateToast(int win_w) {
    bool active = false;
    Uint64 started = 0;
    std::string latest;
    {
        std::lock_guard<std::mutex> lk(g_w->updateLock);
        active = g_w->updateToastActive;
        started = g_w->updateToastStart;
        latest = g_w->update.latest;
        if (active && SDL_GetTicks() - started > kUpdateToastMs) {
            g_w->updateToastActive = false;
            active = false;
        }
    }
    if (!active) return;
    ImGui::SetNextWindowPos(ImVec2((float)win_w - 18.0f, 18.0f), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.90f);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                             ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
    if (ImGui::Begin("##update_toast", nullptr, flags)) {
        ImGui::TextColored(ImVec4(0.55f, 0.88f, 0.62f, 1.0f), "Update available: %s", latest.c_str());
        ImGui::TextDisabled("Press F1 -> About to install");
    }
    ImGui::End();
}

void DrawModalIfOpen() {
    bool open = false;
    std::string title, text;
    {
        std::lock_guard<std::mutex> lk(g_modalLock);
        open = g_modalOpen;
        title = g_modalTitle;
        text = g_modalText;
    }
    if (open) ImGui::OpenPopup("##bdr_modal");
    if (ImGui::BeginPopupModal("##bdr_modal", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        if (g_titleFont) ImGui::PushFont(g_titleFont);
        ImGui::TextUnformatted(title.c_str());
        if (g_titleFont) ImGui::PopFont();
        ImGui::Spacing();
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::Spacing();
        if (ImGui::Button("OK", ImVec2(100, 0))) {
            std::lock_guard<std::mutex> lk(g_modalLock);
            g_modalOpen = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

/* Draws the main settings / start-screen panel. Returns: 0 = stay open, 1 = Play/Resume, 2 = Quit. */
int DrawMainPanel(int win_w, int win_h) {
    int action = 0;
    float s = g_fontScale;
    float pw = std::min((float)win_w * 0.90f, 780.0f * s);
    float ph = std::min((float)win_h * 0.90f, 640.0f * s);
    ImGui::SetNextWindowPos(ImVec2(win_w * 0.5f, win_h * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(pw, ph), ImGuiCond_Always);

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar |
                             ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("##bdr_settings", nullptr, flags)) {
        /* Header: clean title on left, muted version on right */
        if (g_titleFont) ImGui::PushFont(g_titleFont);
        ImGui::TextUnformatted(g_bootMode ? "Bean Dreams" : "Bean Dreams Settings");
        if (g_titleFont) ImGui::PopFont();
        char ver[32];
        snprintf(ver, sizeof ver, "v%s", BDR_VER_STRING);
        float verW = ImGui::CalcTextSize(ver).x + 6.0f * s;
        ImGui::SameLine(ImGui::GetContentRegionMax().x - verW);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 3.0f * s);
        ImGui::TextDisabled("%s", ver);
        ImGui::Separator();
        ImGui::Spacing();

    if (g_bootMode) {
        DrawInstallStatus();
        /* Surface an available / in-progress / completed update right on the start screen so
         * players don't have to remember to check the About tab. */
        RtUpdate u{};
        int uPct = 0;
        bool uApplied = false;
        std::string uErr;
        {
            std::lock_guard<std::mutex> lk(g_w->updateLock);
            u = g_w->update;
            uPct = g_w->updatePct;
            uApplied = g_w->updateApplied;
            uErr = g_w->updateErr;
        }
        bool uApplying = g_w->updateApplying.load();
        if (uApplied || uApplying || u.state == RT_UPDATE_AVAILABLE) {
            if (uApplying) {
                char lbl[48];
                snprintf(lbl, sizeof lbl, "Downloading update... %d%%", uPct);
                ImGui::ProgressBar(uPct / 100.0f, ImVec2(-FLT_MIN, 0), lbl);
            } else if (uApplied) {
                const char *btn = "Restart now";
                float padX = ImGui::GetStyle().FramePadding.x * 2.0f + 6.0f * s;
                float btnW = ImGui::CalcTextSize(btn).x + padX;
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(ImVec4(0.55f, 0.88f, 0.62f, 1.0f), "Update installed! Restart to use the new version.");
                ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 12.0f * s, ImGui::GetContentRegionMax().x - btnW));
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.17f, 0.52f, 0.24f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.64f, 0.30f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.14f, 0.44f, 0.20f, 1.0f));
                if (ImGui::Button(btn, ImVec2(btnW, 0))) { rt_settings_save(&g_S); g_restartRequested = true; }
                ImGui::PopStyleColor(3);
            } else if (u.state == RT_UPDATE_AVAILABLE) {
#ifdef __APPLE__
                const char *btn = "Open Releases";
#else
                const char *btn = "Update now";
#endif
                float padX = ImGui::GetStyle().FramePadding.x * 2.0f + 6.0f * s;
                float btnW = ImGui::CalcTextSize(btn).x + padX;
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(ImVec4(0.46f, 0.72f, 1.00f, 1.0f), "Update available: %s", u.latest);
                ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 12.0f * s, ImGui::GetContentRegionMax().x - btnW));
                if (ImGui::Button(btn, ImVec2(btnW, 0))) {
#ifdef __APPLE__
                    SDL_OpenURL("https://github.com/Tacitts/BeanDreamsRecomp/releases/latest");
#else
                    StartUpdateApply();
#endif
                }
                if (!uErr.empty()) ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.40f, 1.0f), "%s", uErr.c_str());
            }
            ImGui::Spacing();
        }
    }

        /* Tabs with bordered content region */
        float footerH = ImGui::GetFrameHeightWithSpacing() * 1.6f;
        if (ImGui::BeginTabBar("##bdr_tabs")) {
            if (ImGui::BeginTabItem("Display")) {
                ImGui::BeginChild("d", ImVec2(0, -footerH), ImGuiChildFlags_Borders);
                DrawDisplayTab();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Audio & Extras")) {
                ImGui::BeginChild("e", ImVec2(0, -footerH), ImGuiChildFlags_Borders);
                DrawAudioExtrasTab();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Controls")) {
                ImGui::BeginChild("c", ImVec2(0, -footerH), ImGuiChildFlags_Borders);
                DrawControlsTab();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Saves")) {
                ImGui::BeginChild("s", ImVec2(0, -footerH), ImGuiChildFlags_Borders);
                DrawSavesTab();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Achievements")) {
                ImGui::BeginChild("a", ImVec2(0, -footerH), ImGuiChildFlags_Borders);
                DrawAchievementsTab();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("About")) {
                ImGui::BeginChild("b", ImVec2(0, -footerH), ImGuiChildFlags_Borders);
                DrawAboutTab();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }

        /* Footer (matching Peggle 2 layout) */
        ImGui::Spacing();
        if (g_bootMode) {
            bool installed = rt_game_installed() != 0;
            bool needsRebuild = installed && rt_game_needs_rebuild() != 0;
            bool canPlay = installed && !needsRebuild && !g_w->installing.load();

            ImVec2 playSize(110.0f * s, 32.0f * s);
            ImVec2 quitSize(76.0f * s, 32.0f * s);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.17f, 0.52f, 0.24f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.64f, 0.30f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.14f, 0.44f, 0.20f, 1.0f));
            ImGui::BeginDisabled(!canPlay);
            if (ImGui::Button("Play", playSize)) action = 1;
            ImGui::EndDisabled();
            ImGui::PopStyleColor(3);
            if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
            ImGui::SameLine();
            if (ImGui::Button("Quit", quitSize)) action = 2;
            ImGui::SameLine(0, 14.0f * s);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f * s);
            bool skip = g_S.skip_launcher != 0;
            if (ImGui::Checkbox("Don't show at startup (F1 in-game)", &skip)) g_S.skip_launcher = skip ? 1 : 0;
        } else {
            if (ImGui::Button("Back to game", ImVec2(126.0f * s, 32.0f * s))) action = 1;
            ImGui::SameLine();
            if (ImGui::Button("Quit", ImVec2(76.0f * s, 32.0f * s))) action = 2;
            ImGui::SameLine(0, 14.0f * s);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f * s);
            bool skip = g_S.skip_launcher != 0;
            if (ImGui::Checkbox("Don't show launcher at startup", &skip)) g_S.skip_launcher = skip ? 1 : 0;
            const char *hint = "F1 or Esc saves";
            float hintW = ImGui::CalcTextSize(hint).x + 6.0f * s;
            float rightX = ImGui::GetContentRegionMax().x - hintW;
            if (rightX > ImGui::GetCursorPosX() + 12.0f * s) {
                ImGui::SameLine(rightX);
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f * s);
                ImGui::TextDisabled("%s", hint);
            }
        }

        DrawModalIfOpen();
    }
    ImGui::End();
    return action;
}

void PollBackgroundWorkers() {
    if (g_w->artNeedsReload.exchange(false)) LoadTitleArt();
    bool done = false;
    int code = 0;
    std::string err;
    {
        std::lock_guard<std::mutex> lk(g_w->installLock);
        if (g_w->installDoneFlag) {
            done = true;
            code = g_w->installDoneCode;
            err = g_w->installErr;
            g_w->installDoneFlag = false;
        }
    }
    if (done) {
        if (code == 0) {
            rt_game_icon_extract();
            StartTitleGrab();
            LoadAchievements();
            RefreshBackups();
        } else {
            ShowModal("Install failed", err.empty() ? "Could not install from APK." : err.c_str());
        }
    }
}

} /* namespace */

extern "C" {

int rt_settings_overlay_init(SDL_Window *win, SDL_GLContext ctx) {
    if (g_ready) return 1;
    g_win = win;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplSDL3_InitForOpenGL(win, ctx);
    ImGui_ImplOpenGL3_Init("#version 100");
    ImGui_ImplOpenGL3_CreateDeviceObjects();
#ifdef _WIN32
    /* Prevent desktop WGL drivers from double-gamma-encoding sRGB colors in windowed mode */
    if (auto pDisable = (void (*)(unsigned))SDL_GL_GetProcAddress("glDisable")) {
        pDisable(0x8DB9); /* GL_FRAMEBUFFER_SRGB */
        if (auto pErr = (unsigned (*)(void))SDL_GL_GetProcAddress("glGetError")) (void)pErr();
    }
#endif
    int w = 1280, h = 720;
    SDL_GetWindowSize(win, &w, &h);
    EnsureScale(h);
    g_S = rt_settings_load();
    g_ready = true;
    return 1;
}

void rt_settings_overlay_shutdown(void) {
    if (!g_ready) return;
    g_w->grabCancel = 1;
    if (g_artTex) { rt_overlay_texture_free(g_artTex); g_artTex = 0; }
    for (unsigned t : g_achTex) if (t) rt_overlay_texture_free(t);
    g_achTex.clear();
    g_achLoaded = false;
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    g_ready = false;
}

int rt_settings_overlay_boot(SDL_Window *win) {
    if (!g_ready) return 1;
    g_bootMode = true;
    g_open = true;
    g_capAction = -1;
    g_S = rt_settings_load();
    LoadTitleArt();
    StartTitleGrab();
    LoadAchievements();
    RefreshBackups();
    StartUpdateCheck(false);
    SDL_ShowCursor();

    int result = 0; /* 0 = quit, 1 = play */
    bool running = true;
    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_EVENT_QUIT) { running = false; result = 0; break; }
            if (ev.type == SDL_EVENT_DROP_FILE && ev.drop.data && !g_w->installing.load()) {
                StartInstallFrom(ev.drop.data);
                continue;
            }
            if (g_capAction >= 0) {
                if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat) {
                    if (ev.key.key == SDLK_ESCAPE) { g_capAction = -1; continue; }
                    if (ev.key.key == SDLK_DELETE) {
                        char *dst = g_capSlot == 0 ? g_S.key1[g_capAction] : (g_capSlot == 1 ? g_S.key2[g_capAction] : g_S.pad[g_capAction]);
                        dst[0] = 0;
                        g_capAction = -1;
                        continue;
                    }
                    if (g_capSlot < 2) {
                        const char *name = SDL_GetKeyName(ev.key.key);
                        if (name && *name) {
                            char *dst = g_capSlot == 0 ? g_S.key1[g_capAction] : g_S.key2[g_capAction];
                            snprintf(dst, 32, "%s", name);
                        }
                        g_capAction = -1;
                        continue;
                    }
                } else if (ev.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && g_capSlot == 2) {
                    const char *name = SDL_GetGamepadStringForButton((SDL_GamepadButton)ev.gbutton.button);
                    if (name && *name) snprintf(g_S.pad[g_capAction], 32, "%s", name);
                    g_capAction = -1;
                    continue;
                }
            } else if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat &&
                       (ev.key.key == SDLK_F11 || (ev.key.key == SDLK_RETURN && (ev.key.mod & SDL_KMOD_ALT)))) {
                g_S.fullscreen = !g_S.fullscreen;
                SDL_SetWindowFullscreen(win, g_S.fullscreen != 0);
                continue;
            } else if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat && ev.key.key == SDLK_RETURN) {
                if (rt_game_installed() && !rt_game_needs_rebuild() && !g_w->installing.load() && !ImGui::GetIO().WantTextInput) {
                    running = false;
                    result = 1;
                    break;
                }
            }
            ImGui_ImplSDL3_ProcessEvent(&ev);
        }
        if (!running) break;

        PollBackgroundWorkers();

        int pw = 1280, ph = 720, lw = 1280, lh = 720;
        SDL_GetWindowSizeInPixels(win, &pw, &ph);
        SDL_GetWindowSize(win, &lw, &lh);
        EnsureScale(lh);

        rt_overlay_begin(pw, ph);
        rt_overlay_clear(0.05f, 0.06f, 0.08f);
        rt_overlay_end();

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        int dw = (int)ImGui::GetIO().DisplaySize.x;
        int dh = (int)ImGui::GetIO().DisplaySize.y;
        DrawBackdrop(dw, dh);
        int prevFs = g_S.fullscreen;
        int act = DrawMainPanel(dw, dh);
        if (g_S.fullscreen != prevFs) SDL_SetWindowFullscreen(win, g_S.fullscreen != 0);
        if (g_restartRequested) { running = false; result = 0; }
        else if (act == 1) { running = false; result = 1; }
        else if (act == 2) { running = false; result = 0; }

        ImGui::Render();
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        SDL_GL_SwapWindow(win);
        SDL_Delay(8);
    }

    rt_settings_save(&g_S);
    g_bootMode = false;
    g_open = false;
    g_w->grabCancel = 1;
    return result;
}

void rt_settings_overlay_start_update_check(void) {
    StartUpdateCheck(true);
}

void rt_settings_overlay_toggle(void) {
    if (!g_ready || g_bootMode) return;
    if (!g_open) {
        g_S = rt_settings_load();
        LoadAchievements();
        RefreshBackups();
        g_capAction = -1;
        g_statusBanner.clear();
        g_open = true;
        SDL_ShowCursor();
    } else {
        rt_settings_save(&g_S);
        g_open = false;
        g_closed = true;
    }
}

int rt_settings_overlay_open(void) { return g_open ? 1 : 0; }

int rt_settings_overlay_event(const SDL_Event *ev) {
    if (!g_ready || !g_open) return 0;
    if (ev->type == SDL_EVENT_KEY_DOWN && !ev->key.repeat) {
        if (g_capAction >= 0) {
            if (ev->key.key == SDLK_ESCAPE) { g_capAction = -1; return 1; }
            if (ev->key.key == SDLK_DELETE) {
                char *dst = g_capSlot == 0 ? g_S.key1[g_capAction] : (g_capSlot == 1 ? g_S.key2[g_capAction] : g_S.pad[g_capAction]);
                dst[0] = 0;
                g_capAction = -1;
                return 1;
            }
            if (g_capSlot < 2) {
                const char *name = SDL_GetKeyName(ev->key.key);
                if (name && *name) {
                    char *dst = g_capSlot == 0 ? g_S.key1[g_capAction] : g_S.key2[g_capAction];
                    snprintf(dst, 32, "%s", name);
                }
                g_capAction = -1;
                return 1;
            }
        } else if (ev->key.key == SDLK_F1 || ev->key.key == SDLK_ESCAPE) {
            rt_settings_overlay_toggle();
            return 1;
        }
    } else if (ev->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && g_capAction >= 0 && g_capSlot == 2) {
        const char *name = SDL_GetGamepadStringForButton((SDL_GamepadButton)ev->gbutton.button);
        if (name && *name) snprintf(g_S.pad[g_capAction], 32, "%s", name);
        g_capAction = -1;
        return 1;
    }
    ImGui_ImplSDL3_ProcessEvent(ev);
    return 1;
}

int rt_settings_overlay_take_closed(void) {
    if (!g_closed) return 0;
    g_closed = false;
    return 1;
}

int rt_settings_overlay_quit_requested(void) { return g_quitRequested ? 1 : 0; }

int rt_settings_overlay_restart_requested(void) { return g_restartRequested ? 1 : 0; }

void rt_settings_overlay_draw(int win_w, int win_h) {
    (void)win_w; (void)win_h;
    if (!g_ready) return;
    bool toastActive = false;
    {
        std::lock_guard<std::mutex> lk(g_w->updateLock);
        toastActive = g_w->updateToastActive;
    }
    if (!g_open && !toastActive) return;

    int lw = 1280, lh = 720;
    if (g_win) SDL_GetWindowSize(g_win, &lw, &lh);
    EnsureScale(lh);
    rt_overlay_bind_fb(0);
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();

    int dw = (int)ImGui::GetIO().DisplaySize.x;
    int dh = (int)ImGui::GetIO().DisplaySize.y;
    if (g_open) {
        ImGui::GetBackgroundDrawList()->AddRectFilled(
            ImVec2(0, 0), ImVec2((float)dw, (float)dh), IM_COL32(0, 0, 0, 120));
        int act = DrawMainPanel(dw, dh);
        if (g_restartRequested) { g_open = false; }
        else if (act == 1) rt_settings_overlay_toggle();
        else if (act == 2) { rt_settings_save(&g_S); g_open = false; g_quitRequested = true; }
    } else if (toastActive) {
        DrawUpdateToast(dw);
    }

    ImGui::Render();
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
}

} /* extern "C" */
