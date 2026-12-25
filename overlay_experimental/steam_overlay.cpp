#ifdef EMU_OVERLAY

// if you're wondering about text like: ##PopupAcceptInvite
// these are unique labels (keys) for each button/label/text,etc...
// ImGui uses the labels as keys, adding a suffic like "My Text##SomeKey"
// avoids confusing ImGui when another label has the same text "MyText"

#include "overlay/steam_overlay.h"

#include <thread>
#include <string>
#include <sstream>
#include <cctype>
#include <utility>
#include <unordered_set>
#include <unordered_map>
#include <algorithm>
#include <sys/stat.h>
#include <cstdlib>  // std::system
#include <fstream>
#include <cmath>
#include <filesystem>
#include <cstring>
#include <ctime>

#ifdef __WINDOWS__
#include <shellapi.h>
#endif

#include "InGameOverlay/RendererDetector.h"

#include "dll/dll.h"
#include "dll/settings_parser.h"
#include "dll/screenshot_format.h"

// image loading for gallery thumbnails
// local_storage.cpp already defines the IMPLEMENTATION with _STATIC,
// so we must do the same here to avoid linker errors (each .obj gets its own private copy).
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "stb/stb_image.h"
#define STB_IMAGE_RESIZE_STATIC
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb/stb_image_resize2.h"

// translation
#include "overlay/steam_overlay_translations.h"
// fonts
#include "fonts/unifont.hpp"
// builtin audio
#include "overlay/notification.h"

#define URL_WINDOW_NAME "URL Window"

// Set by ShowOverlay() on a closed->open transition; consumed by
// render_main_window() to reset the home UI to its initial screen.
// (A render-time-gap heuristic was used before, but a >500ms frame
// hitch while the overlay stayed open falsely reset the screen.)
static bool home_ui_reset_pending = false;

static constexpr int max_window_id = 10000;
static constexpr int base_notif_window_id  = 0 * max_window_id;
static constexpr int base_friend_window_id = 1 * max_window_id;
static constexpr int base_friend_item_id   = 2 * max_window_id;

// look for the column 'API language code' here: https://partner.steamgames.com/doc/store/localization/languages
static constexpr const char* valid_languages[] = {
    "english",
    "arabic",
    "bulgarian",
    "schinese",
    "tchinese",
    "czech",
    "danish",
    "dutch",
    "finnish",
    "french",
    "german",
    "greek",
    "hungarian",
    "italian",
    "japanese",
    "koreana",
    "norwegian",
    "polish",
    "portuguese",
    "brazilian",
    "romanian",
    "russian",
    "spanish",
    "latam",
    "swedish",
    "thai",
    "turkish",
    "ukrainian",
    "vietnamese",
    "croatian",
    "indonesian",
};


// ListBoxHeader() is deprecated and inlined inside <imgui.h>
// Helper to calculate size from items_count and height_in_items
static inline bool ImGuiHelper_BeginListBox(const char* label, int items_count) {
    int min_items = items_count < 7 ? items_count : 7;
    float height = ImGui::GetTextLineHeightWithSpacing() * (min_items + 0.25f) + ImGui::GetStyle().FramePadding.y * 2.0f;
    return ImGui::BeginListBox(label, ImVec2(0.0f, height));
}



// ---- Popup settings framework (Phase 1) ----
// User-adjustable achievement popup settings, persisted to
// popup_settings.ini in the shared (global) settings folder
// (%APPDATA%\GSE Saves\settings\ on Windows) so they apply to every game,
// and edited from the Shift+Tab overlay. Game-side copies in
// steam_settings/ are ignored (migrated once, see below).
// Defaults are taken from the existing overlay appearance config so that
// behavior is unchanged until the user adjusts something here.
// Session start for the home UI playtime display: captured at DLL load,
// kept in memory only (no disk writes, no record_playtime dependency).
inline long long session_start_ms()
{
    static const long long start = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    return start;
}

namespace popup_cfg {

struct FontSettings {
    float top_size;
    float bottom_size;
    float top_offset;    // design units, added to the first line's base Y
    float bottom_offset; // design units, added to the second line's base Y
};

inline FontSettings default_font_settings(int design)
{
    // PS4 style: size difference only, no bold (user decision, plan B)
    if (design == 4) return FontSettings{26.0f, 20.0f, 5.0f, 0.0f};
    return FontSettings{30.0f, 20.0f, 5.0f, 0.0f};
}

struct PopupSettings {
    bool loaded = false;
    int position = 1; // 0=top_left 1=top_right 2=bot_left 3=bot_right
    std::string sound; // "" = default (existing sounds/overlay_achievement_notification.wav), "none" = mute, otherwise a file name inside notification_sounds/
    int volume = 100; // percent
    float duration_sec = 7.0f;
    float opacity = 1.0f; // background-only opacity (Phase 2)
    float scale = 1.0f;
    int design = 0; // 0=hud 1=orbital 2=pop_light 3=pop_dark 4=ps4
    int animation = 0; // 0=slide 1=fade 2=zoom 3=none
    // per-design font settings (Phase 2.5): hud/orbital/pop_light/pop_dark/ps4
    FontSettings fonts[5] = {
        {30.0f, 20.0f, 5.0f, 0.0f}, {30.0f, 20.0f, 5.0f, 0.0f},
        {30.0f, 20.0f, 5.0f, 0.0f}, {30.0f, 20.0f, 5.0f, 0.0f},
        {26.0f, 20.0f, 5.0f, 0.0f},
    };
    float orbital_hue = 220.0f; // hue of the orbital design's blue elements
    float home_alpha = 0.85f; // Shift+Tab home UI background opacity (master settings)
    int trophy_icon_set = 0; // 0-7 = icon sets a-h, 8 = drawn cup
    int home_lower_card = -1; // -1=auto (progress if data else recent) 0=recent 1=progress
};
constexpr float orbital_default_hue = 220.0f;

inline PopupSettings& get()
{
    static PopupSettings s;
    return s;
}

// Rotate the hue of an RGB color by delta_deg degrees (HSV space,
// saturation/value preserved so shading differences stay intact).
inline void hue_shift(int r, int g, int b, float delta_deg, int &out_r, int &out_g, int &out_b)
{
    if (delta_deg == 0.0f) { out_r = r; out_g = g; out_b = b; return; }
    float fr = r / 255.0f, fg = g / 255.0f, fb = b / 255.0f;
    float mx = fr > fg ? (fr > fb ? fr : fb) : (fg > fb ? fg : fb);
    float mn = fr < fg ? (fr < fb ? fr : fb) : (fg < fb ? fg : fb);
    float d = mx - mn;
    float h = 0.0f;
    if (d > 0.0f) {
        if (mx == fr) h = 60.0f * fmodf((fg - fb) / d, 6.0f);
        else if (mx == fg) h = 60.0f * ((fb - fr) / d + 2.0f);
        else h = 60.0f * ((fr - fg) / d + 4.0f);
    }
    if (h < 0.0f) h += 360.0f;
    float sat = (mx > 0.0f) ? d / mx : 0.0f;
    float val = mx;
    h = fmodf(h + delta_deg, 360.0f);
    if (h < 0.0f) h += 360.0f;
    float c = val * sat;
    float x = c * (1.0f - fabsf(fmodf(h / 60.0f, 2.0f) - 1.0f));
    float m = val - c;
    float rr = 0, gg = 0, bb = 0;
    if (h < 60.0f) { rr = c; gg = x; }
    else if (h < 120.0f) { rr = x; gg = c; }
    else if (h < 180.0f) { gg = c; bb = x; }
    else if (h < 240.0f) { gg = x; bb = c; }
    else if (h < 300.0f) { rr = x; bb = c; }
    else { rr = c; bb = x; }
    out_r = (int)((rr + m) * 255.0f + 0.5f);
    out_g = (int)((gg + m) * 255.0f + 0.5f);
    out_b = (int)((bb + m) * 255.0f + 0.5f);
}

// Shared (global) settings directory, set from the Steam_Overlay
// constructor via Local_Storage::get_global_settings_path(). All custom
// settings (popup_settings.ini, notification_sounds/, rumble_*.txt) live
// here only; game-side steam_settings/ copies are ignored.
inline std::string& shared_settings_dir()
{
    static std::string dir;
    return dir;
}

inline void set_shared_settings_dir(const std::string &dir)
{
    if (!dir.empty()) shared_settings_dir() = dir;
}

inline std::string shared_dir()
{
    if (!shared_settings_dir().empty()) return shared_settings_dir();
    // Fallback before the overlay constructor ran (or if the global path
    // was empty): derive the same folder the global path normally points
    // to. Only if that is impossible use the game settings folder.
    std::string appdata = Local_Storage::get_user_appdata_path();
    if (!appdata.empty() && appdata != " ") {
        return appdata + Local_Storage::settings_storage_folder + PATH_SEPARATOR;
    }
    return Local_Storage::get_game_settings_path();
}

inline bool file_exists(const std::string &path)
{
    std::error_code ec;
    return std::filesystem::is_regular_file(std::filesystem::u8path(path), ec);
}

// One-time migration: copy src to dst only if dst does not exist yet.
inline void migrate_file_once(const std::string &dst, const std::string &src)
{
    if (dst == src || file_exists(dst) || !file_exists(src)) return;
    std::error_code ec;
    std::filesystem::path dst_path = std::filesystem::u8path(dst);
    if (dst_path.has_parent_path()) {
        std::filesystem::create_directories(dst_path.parent_path(), ec);
    }
    std::ifstream in(std::filesystem::u8path(src), std::ios::binary);
    if (!in) return;
    std::ofstream out(dst_path, std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << in.rdbuf();
}

inline void migrate_custom_settings_once()
{
    static bool done = false;
    if (done) return;
    done = true;
    const std::string shared = shared_dir();
    const std::string game = Local_Storage::get_game_settings_path();
    if (shared == game) return;
    migrate_file_once(shared + "popup_settings.ini", game + "popup_settings.ini");
    migrate_file_once(shared + "rumble_vibration_multiplier.txt", game + "rumble_vibration_multiplier.txt");
    migrate_file_once(shared + "rumble_min_duration_ms.txt", game + "rumble_min_duration_ms.txt");
    migrate_file_once(shared + "rumble_haptic_strength.txt", game + "rumble_haptic_strength.txt");
    migrate_file_once(shared + "rumble_debug.txt", game + "rumble_debug.txt");
}

struct TrophyMeta {
    int grade = -1; // 0 bronze 1 silver 2 gold 3 platinum, -1 unknown
    std::string description{};
    bool hidden = false;
    bool has_hidden = false;
};

// Read trophy_metadata/<appid>.json from the shared folder once.
// Format: [{"name": "...", "grade": "bronze|silver|gold|platinum",
//           "description": "...", "hidden": true/false}, ...]
inline const std::unordered_map<std::string, TrophyMeta>& trophy_metadata(uint32 appid)
{
    static std::unordered_map<std::string, TrophyMeta> cache;
    static bool loaded = false;
    if (loaded) return cache;
    loaded = true;
    const std::string path = shared_dir() + "trophy_metadata" + PATH_SEPARATOR +
                             std::to_string(appid) + ".json";
    std::ifstream in(std::filesystem::u8path(path));
    if (!in) return cache;
    try {
        nlohmann::json j;
        in >> j;
        if (!j.is_array()) return cache;
        for (const auto &item : j) {
            if (!item.is_object() || !item.contains("name")) continue;
            TrophyMeta meta;
            const std::string grade = item.value("grade", std::string());
            if (grade == "platinum") meta.grade = 3;
            else if (grade == "gold") meta.grade = 2;
            else if (grade == "silver") meta.grade = 1;
            else if (grade == "bronze") meta.grade = 0;
            meta.description = item.value("description", std::string());
            if (item.contains("hidden") && item["hidden"].is_boolean()) {
                meta.hidden = item["hidden"].get<bool>();
                meta.has_hidden = true;
            }
            cache[item.value("name", std::string())] = meta;
        }
    } catch (...) {
        cache.clear();
    }
    return cache;
}

// ---- Trophy rank icon image sets ----
// PNG files in the shared folder: trophy_icons/<set>_<grade>.png where
// set is a-h and grade is bronze|silver|gold|platinum (256x256 RGBA).
// Loaded lazily on first use and cached as GPU textures; no per-frame
// disk access. Missing/broken files fall back to the drawn cup.
struct TrophyIconTex {
    InGameOverlay::RendererResource_t *tex = nullptr;
    std::vector<unsigned char> pixels; // kept alive for AttachResource
    bool tried = false;
};

inline TrophyIconTex& trophy_icon_slot(int set, int grade)
{
    static TrophyIconTex slots[8][4];
    return slots[set][grade];
}

// Forget failed load attempts for a set so re-selecting it in the
// master settings retries (e.g. after the user copies the PNGs in).
inline void trophy_icon_retry(int set)
{
    if (set < 0 || set > 7) return;
    for (int g = 0; g < 4; ++g) {
        auto &slot = trophy_icon_slot(set, g);
        if (!slot.tex) slot.tried = false;
    }
}

// Returns the texture id for (set, grade), or 0 if unavailable.
// grade: 0 bronze 1 silver 2 gold 3 platinum. Platinum without its own
// file reuses the silver icon and sets *platinum_tint so the caller can
// apply a pale blue-white tint.
inline unsigned long long trophy_icon_texture(InGameOverlay::RendererHook_t *renderer,
                                              int set, int grade, bool *platinum_tint)
{
    if (platinum_tint) *platinum_tint = false;
    if (!renderer || set < 0 || set > 7 || grade < 0 || grade > 3) return 0;
    static const char *grade_names[] = {"bronze", "silver", "gold", "platinum"};
    auto &slot = trophy_icon_slot(set, grade);
    if (!slot.tried) {
        slot.tried = true;
        const std::string path = shared_dir() + "trophy_icons" + PATH_SEPARATOR +
                                 std::string(1, (char)('a' + set)) + "_" +
                                 grade_names[grade] + ".png";
        std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
        if (in) {
            std::vector<char> data((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            int img_w = 0, img_h = 0;
            unsigned char *img = data.empty() ? nullptr :
                stbi_load_from_memory((const unsigned char *)data.data(),
                                      (int)data.size(), &img_w, &img_h, nullptr, 4);
            if (img && img_w > 0 && img_h > 0) {
                slot.pixels.assign(img, img + (size_t)img_w * (size_t)img_h * 4);
                slot.tex = renderer->CreateResource();
                if (slot.tex) {
                    slot.tex->AttachResource(slot.pixels.data(),
                                             (uint32_t)img_w, (uint32_t)img_h);
                }
            }
            if (img) stbi_image_free(img);
        }
    }
    if (slot.tex && slot.tex->GetResourceId() != 0) return slot.tex->GetResourceId();
    if (grade == 3) {
        unsigned long long silver = trophy_icon_texture(renderer, set, 1, nullptr);
        if (silver && platinum_tint) *platinum_tint = true;
        return silver;
    }
    return 0;
}

inline std::string settings_file_path()
{
    return shared_dir() + "popup_settings.ini";
}

inline std::string sound_dir_path()
{
    return shared_dir() + "notification_sounds" + PATH_SEPARATOR;
}

inline std::string trim(const std::string &str)
{
    size_t begin = str.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return "";
    size_t end = str.find_last_not_of(" \t\r\n");
    return str.substr(begin, end - begin + 1);
}

inline void clamp_all(PopupSettings &s)
{
    if (s.position < 0 || s.position > 3) s.position = 1;
    if (s.volume < 0) s.volume = 0;
    if (s.volume > 100) s.volume = 100;
    if (s.duration_sec < 2.0f) s.duration_sec = 2.0f;
    if (s.duration_sec > 15.0f) s.duration_sec = 15.0f;
    if (s.opacity < 0.0f) s.opacity = 0.0f;
    if (s.opacity > 1.0f) s.opacity = 1.0f;
    if (s.scale < 0.7f) s.scale = 0.7f;
    if (s.scale > 1.5f) s.scale = 1.5f;
    if (s.design < 0 || s.design > 4) s.design = 0;
    if (s.animation < 0 || s.animation > 3) s.animation = 0;
    for (auto &f : s.fonts) {
        if (f.top_size < 18.0f) f.top_size = 18.0f;
        if (f.top_size > 36.0f) f.top_size = 36.0f;
        if (f.bottom_size < 14.0f) f.bottom_size = 14.0f;
        if (f.bottom_size > 28.0f) f.bottom_size = 28.0f;
        if (f.top_offset < -10.0f) f.top_offset = -10.0f;
        if (f.top_offset > 15.0f) f.top_offset = 15.0f;
        if (f.bottom_offset < -10.0f) f.bottom_offset = -10.0f;
        if (f.bottom_offset > 15.0f) f.bottom_offset = 15.0f;
    }
    if (s.orbital_hue < 0.0f) s.orbital_hue = 0.0f;
    if (s.orbital_hue > 360.0f) s.orbital_hue = 360.0f;
    if (s.home_alpha < 0.3f) s.home_alpha = 0.3f;
    if (s.home_alpha > 1.0f) s.home_alpha = 1.0f;
    if (s.trophy_icon_set < 0 || s.trophy_icon_set > 8) s.trophy_icon_set = 0;
}

// Load once. Defaults mirror the current config-driven behavior.
inline void ensure_loaded(Settings *settings)
{
    PopupSettings &s = get();
    if (s.loaded) return;
    s.loaded = true;

    if (settings) {
        switch (settings->overlay_appearance.ach_earned_pos) {
            case Overlay_Appearance::NotificationPosition::top_left:  s.position = 0; break;
            case Overlay_Appearance::NotificationPosition::top_right:
            case Overlay_Appearance::NotificationPosition::top_center: s.position = 1; break;
            case Overlay_Appearance::NotificationPosition::bot_left:
            case Overlay_Appearance::NotificationPosition::bot_center: s.position = 2; break;
            case Overlay_Appearance::NotificationPosition::bot_right: s.position = 3; break;
        }
        if (settings->overlay_appearance.notification_duration_achievement > 0) {
            s.duration_sec = settings->overlay_appearance.notification_duration_achievement / 1000.0f;
        }
    }

    migrate_custom_settings_once();
    // u8path: shared folder may contain non-ANSI characters (e.g. a
    // Japanese Windows user name); narrow-path streams would fail silently
    std::ifstream in(std::filesystem::u8path(settings_file_path()));
    if (!in) return; // no file yet: keep defaults, file is created on first change

    bool from_file = false;
    bool has_legacy_title_offset = false;
    bool has_font_top_offset = false;
    float legacy_title_offset = 5.0f;
    std::string line;
    while (std::getline(in, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(line.substr(0, eq));
        std::string value = trim(line.substr(eq + 1));
        try {
            if (key == "position") {
                if (value == "top_left") s.position = 0;
                else if (value == "top_right") s.position = 1;
                else if (value == "bot_left") s.position = 2;
                else if (value == "bot_right") s.position = 3;
                from_file = true;
            } else if (key == "sound") {
                s.sound = (value == "default") ? "" : value;
                from_file = true;
            } else if (key == "volume") {
                s.volume = std::stoi(value);
                from_file = true;
            } else if (key == "duration_sec") {
                s.duration_sec = std::stof(value);
                from_file = true;
            } else if (key == "opacity") {
                s.opacity = std::stof(value);
                from_file = true;
            } else if (key == "scale") {
                s.scale = std::stof(value);
                from_file = true;
            } else if (key == "design") {
                if (value == "hud") s.design = 0;
                else if (value == "orbital") s.design = 1;
                else if (value == "pop_light") s.design = 2;
                else if (value == "pop_dark") s.design = 3;
                else if (value == "ps4") s.design = 4;
                from_file = true;
            } else if (key == "animation") {
                if (value == "slide") s.animation = 0;
                else if (value == "fade") s.animation = 1;
                else if (value == "zoom") s.animation = 2;
                else if (value == "none") s.animation = 3;
                from_file = true;
            } else if (key == "title_offset") {
                // legacy (Phase 2): migrated to every design's top offset
                // unless per-design font keys are present
                legacy_title_offset = std::stof(value);
                has_legacy_title_offset = true;
                from_file = true;
            } else if (key == "orbital_hue") {
                s.orbital_hue = std::stof(value);
                from_file = true;
            } else if (key == "home_alpha") {
                s.home_alpha = std::stof(value);
                from_file = true;
            } else if (key == "home_lower_card") {
                if (value == "recent") s.home_lower_card = 0;
                else if (value == "progress") s.home_lower_card = 1;
                from_file = true;
            } else if (key == "trophy_icon_set") {
                if (value.size() == 1 && value[0] >= 'a' && value[0] <= 'h') {
                    s.trophy_icon_set = value[0] - 'a';
                } else if (value == "drawn") {
                    s.trophy_icon_set = 8;
                }
                from_file = true;
            } else if (key.rfind("font_", 0) == 0) {
                static const char *design_names[] = { "hud", "orbital", "pop_light", "pop_dark", "ps4" };
                for (int di = 0; di < 5; ++di) {
                    std::string prefix = std::string("font_") + design_names[di] + "_";
                    if (key.rfind(prefix, 0) != 0) continue;
                    std::string field = key.substr(prefix.size());
                    if (field == "top_size") s.fonts[di].top_size = std::stof(value);
                    else if (field == "bottom_size") s.fonts[di].bottom_size = std::stof(value);
                    else if (field == "top_offset") { s.fonts[di].top_offset = std::stof(value); has_font_top_offset = true; }
                    else if (field == "bottom_offset") s.fonts[di].bottom_offset = std::stof(value);
                    else continue;
                    from_file = true;
                    break;
                }
            }
        } catch (...) {
            // ignore malformed values, keep the default for that key
        }
    }
    if (has_legacy_title_offset && !has_font_top_offset) {
        for (auto &f : s.fonts) f.top_offset = legacy_title_offset;
    }
    if (from_file) clamp_all(s);
}

inline void save()
{
    const PopupSettings &s = get();
    {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::u8path(shared_dir()), ec);
    }
    std::ofstream out(std::filesystem::u8path(settings_file_path()), std::ios::trunc);
    if (!out) return;
    static const char *pos_names[] = { "top_left", "top_right", "bot_left", "bot_right" };
    out << "; achievement popup settings (edited from the Shift+Tab overlay)\n";
    out << "position=" << pos_names[(s.position >= 0 && s.position <= 3) ? s.position : 1] << "\n";
    out << "sound=" << (s.sound.empty() ? "default" : s.sound) << "\n";
    out << "volume=" << s.volume << "\n";
    out << "duration_sec=" << s.duration_sec << "\n";
    out << "opacity=" << s.opacity << "\n";
    out << "scale=" << s.scale << "\n";
    static const char *design_names[] = { "hud", "orbital", "pop_light", "pop_dark", "ps4" };
    out << "design=" << design_names[(s.design >= 0 && s.design <= 4) ? s.design : 0] << "\n";
    static const char *anim_names[] = { "slide", "fade", "zoom", "none" };
    out << "animation=" << anim_names[(s.animation >= 0 && s.animation <= 3) ? s.animation : 0] << "\n";
    for (int di = 0; di < 5; ++di) {
        std::string prefix = std::string("font_") + design_names[di] + "_";
        out << prefix << "top_size=" << s.fonts[di].top_size << "\n";
        out << prefix << "bottom_size=" << s.fonts[di].bottom_size << "\n";
        out << prefix << "top_offset=" << s.fonts[di].top_offset << "\n";
        out << prefix << "bottom_offset=" << s.fonts[di].bottom_offset << "\n";
    }
    out << "orbital_hue=" << s.orbital_hue << "\n";
    out << "home_alpha=" << s.home_alpha << "\n";
    if (s.trophy_icon_set >= 0 && s.trophy_icon_set <= 7) {
        out << "trophy_icon_set=" << (char)('a' + s.trophy_icon_set) << "\n";
    } else {
        out << "trophy_icon_set=drawn\n";
    }
    if (s.home_lower_card == 0) out << "home_lower_card=recent\n";
    else if (s.home_lower_card == 1) out << "home_lower_card=progress\n";
}

// List .wav file names (not paths) inside the shared notification_sounds/ folder
inline std::vector<std::string> scan_sounds()
{
    std::vector<std::string> result;
    std::error_code ec;
    std::filesystem::directory_iterator it(
        std::filesystem::u8path(sound_dir_path()),
        std::filesystem::directory_options::skip_permission_denied, ec);
    if (ec) return result;
    for (const auto &entry : it) {
        std::error_code ec2;
        if (!entry.is_regular_file(ec2)) continue;
        std::string name = entry.path().filename().u8string();
        if (name.size() > 4) {
            std::string ext = name.substr(name.size() - 4);
            for (auto &c : ext) c = (char)std::tolower((unsigned char)c);
            if (ext == ".wav") result.push_back(name);
        }
    }
    std::sort(result.begin(), result.end());
    return result;
}

// Load (and cache) a wav file from notification_sounds/ by file name.
inline const std::vector<char>* load_sound_file(const std::string &name)
{
    static std::string cached_name;
    static std::vector<char> cached_data;
    if (name == cached_name && !cached_data.empty()) return &cached_data;

    cached_name = name;
    cached_data.clear();
    std::ifstream in(std::filesystem::u8path(sound_dir_path() + name), std::ios::binary);
    if (!in) return nullptr;
    cached_data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (cached_data.empty()) return nullptr;
    return &cached_data;
}

inline uint32 read_le32(const char *p)
{
    return (uint32)(unsigned char)p[0] | ((uint32)(unsigned char)p[1] << 8) |
           ((uint32)(unsigned char)p[2] << 16) | ((uint32)(unsigned char)p[3] << 24);
}

inline uint16 read_le16(const char *p)
{
    return (uint16)((unsigned char)p[0] | ((unsigned char)p[1] << 8));
}

// Scale PCM samples in-place. Returns false for unsupported formats
// (caller then plays the sound unscaled).
inline bool scale_wav_volume(std::vector<char> &data, float volume)
{
    if (data.size() < 44) return false;
    if (std::memcmp(&data[0], "RIFF", 4) != 0 || std::memcmp(&data[8], "WAVE", 4) != 0) return false;

    uint16 audio_format = 0;
    uint16 bits_per_sample = 0;
    size_t pos = 12;
    while (pos + 8 <= data.size()) {
        const char *chunk_id = &data[pos];
        uint32 chunk_size = read_le32(&data[pos + 4]);
        size_t chunk_data = pos + 8;
        if (chunk_data + chunk_size > data.size()) chunk_size = (uint32)(data.size() - chunk_data);

        if (std::memcmp(chunk_id, "fmt ", 4) == 0 && chunk_size >= 16) {
            audio_format = read_le16(&data[chunk_data]);
            bits_per_sample = read_le16(&data[chunk_data + 14]);
            // WAVE_FORMAT_EXTENSIBLE: real format is in the SubFormat GUID
            if (audio_format == 0xFFFE && chunk_size >= 40) {
                audio_format = read_le16(&data[chunk_data + 24]);
            }
        } else if (std::memcmp(chunk_id, "data", 4) == 0) {
            if (audio_format != 1 && audio_format != 3) return false; // only PCM / IEEE float
            char *samples = &data[chunk_data];
            size_t bytes = chunk_size;
            if (audio_format == 3 && bits_per_sample == 32) {
                for (size_t i = 0; i + 4 <= bytes; i += 4) {
                    float v;
                    std::memcpy(&v, samples + i, 4);
                    v *= volume;
                    if (v > 1.0f) v = 1.0f;
                    if (v < -1.0f) v = -1.0f;
                    std::memcpy(samples + i, &v, 4);
                }
            } else if (bits_per_sample == 16) {
                for (size_t i = 0; i + 2 <= bytes; i += 2) {
                    int32 v = (int16)read_le16(samples + i);
                    v = (int32)(v * volume);
                    if (v > 32767) v = 32767;
                    if (v < -32768) v = -32768;
                    samples[i] = (char)(v & 0xFF);
                    samples[i + 1] = (char)((v >> 8) & 0xFF);
                }
            } else if (bits_per_sample == 8) {
                for (size_t i = 0; i < bytes; ++i) {
                    int32 v = (int32)(unsigned char)samples[i] - 128;
                    v = (int32)(v * volume) + 128;
                    if (v > 255) v = 255;
                    if (v < 0) v = 0;
                    samples[i] = (char)v;
                }
            } else if (bits_per_sample == 24) {
                for (size_t i = 0; i + 3 <= bytes; i += 3) {
                    int32 v = (unsigned char)samples[i] | ((unsigned char)samples[i + 1] << 8) | ((unsigned char)samples[i + 2] << 16);
                    if (v & 0x800000) v |= (int32)0xFF000000;
                    v = (int32)(v * volume);
                    if (v > 8388607) v = 8388607;
                    if (v < -8388608) v = -8388608;
                    samples[i] = (char)(v & 0xFF);
                    samples[i + 1] = (char)((v >> 8) & 0xFF);
                    samples[i + 2] = (char)((v >> 16) & 0xFF);
                }
            } else if (bits_per_sample == 32) {
                for (size_t i = 0; i + 4 <= bytes; i += 4) {
                    int32 v = (int32)read_le32(samples + i);
                    double scaled = (double)v * volume;
                    if (scaled > 2147483647.0) scaled = 2147483647.0;
                    if (scaled < -2147483648.0) scaled = -2147483648.0;
                    uint32 out_v = (uint32)(int32)scaled;
                    samples[i] = (char)(out_v & 0xFF);
                    samples[i + 1] = (char)((out_v >> 8) & 0xFF);
                    samples[i + 2] = (char)((out_v >> 16) & 0xFF);
                    samples[i + 3] = (char)((out_v >> 24) & 0xFF);
                }
            } else {
                return false;
            }
            return true;
        }
        pos = chunk_data + chunk_size + (chunk_size & 1); // chunks are word-aligned
    }
    return false;
}

// Play wav data from memory at the configured volume (PlaySound has no
// volume control, so samples are scaled in a persistent copy).
inline void play_wav(const char *data, size_t size)
{
#ifdef __WINDOWS__
    const PopupSettings &s = get();
    if (!data || !size || s.volume <= 0) return;
    if (s.volume >= 100) {
        PlaySoundA((LPCSTR)data, NULL, SND_ASYNC | SND_MEMORY);
        return;
    }
    // SND_ASYNC|SND_MEMORY requires the buffer to stay valid while playing,
    // so keep it in a static buffer (a new sound replaces the previous one).
    static std::vector<char> play_buffer;
    play_buffer.assign(data, data + size);
    scale_wav_volume(play_buffer, s.volume / 100.0f); // unsupported formats play unscaled
    PlaySoundA((LPCSTR)&play_buffer[0], NULL, SND_ASYNC | SND_MEMORY);
#else
    (void)data; (void)size;
#endif
}

// Play the selected notification sound. default_data is the previously
// loaded sounds/overlay_achievement_notification.wav content (may be null).
inline void play_selected(const std::vector<char> *default_data)
{
    const PopupSettings &s = get();
    if (s.sound == "none" || s.volume <= 0) return;
    if (!s.sound.empty()) {
        const std::vector<char> *custom = load_sound_file(s.sound);
        if (custom && !custom->empty()) {
            play_wav(&(*custom)[0], custom->size());
            return;
        }
        // missing/unreadable custom file: fall back to the default sound
    }
    if (default_data && !default_data->empty()) {
        play_wav(&(*default_data)[0], default_data->size());
    }
}

} // namespace popup_cfg


void Steam_Overlay::overlay_run_callback(void* object)
{
    // PRINT_DEBUG_ENTRY();
    Steam_Overlay* _this = reinterpret_cast<Steam_Overlay*>(object);
    _this->steam_run_callback();
}

void Steam_Overlay::overlay_networking_callback(void* object, Common_Message* msg)
{
    Steam_Overlay* _this = reinterpret_cast<Steam_Overlay*>(object);
    _this->networking_msg_received(msg);
}

void Steam_Overlay::parse_key_combo()
{
    static const std::unordered_map<InGameOverlay::ToggleKey, std::string_view> KEYS_MAP {
        { InGameOverlay::ToggleKey::SHIFT, "shift" },
        { InGameOverlay::ToggleKey::CTRL,  "ctrl"  },
        { InGameOverlay::ToggleKey::ALT,   "alt"   },
        { InGameOverlay::ToggleKey::TAB,   "tab"   },
        { InGameOverlay::ToggleKey::F1,    "fn1"   },
        { InGameOverlay::ToggleKey::F2,    "fn2"   },
        { InGameOverlay::ToggleKey::F3,    "fn3"   },
        { InGameOverlay::ToggleKey::F4,    "fn4"   },
        { InGameOverlay::ToggleKey::F5,    "fn5"   },
        { InGameOverlay::ToggleKey::F6,    "fn6"   },
        { InGameOverlay::ToggleKey::F7,    "fn7"   },
        { InGameOverlay::ToggleKey::F8,    "fn8"   },
        { InGameOverlay::ToggleKey::F9,    "fn9"   },
        { InGameOverlay::ToggleKey::F10,   "fn10"  },
        { InGameOverlay::ToggleKey::F11,   "fn11"  },
        { InGameOverlay::ToggleKey::F12,   "fn12"  },
    };

    std::unordered_set<InGameOverlay::ToggleKey> keys_combo{};
    bool use_default = false;
    if (settings->overlay_toggle_keys.empty()) {
        use_default = true;
    } else {
        for (const auto &key_name : settings->overlay_toggle_keys) {
            auto key_it = std::find_if(KEYS_MAP.cbegin(), KEYS_MAP.cend(), [&key_name](decltype(*KEYS_MAP.cbegin()) const &item) {
                return common_helpers::str_cmp_insensitive(item.second, key_name);
            });
            if (KEYS_MAP.cend() != key_it) {
                keys_combo.insert(key_it->first);
            } else {
                use_default = true;
                PRINT_DEBUG("[X] Unknown key '%s', using default key combo Shift + Tab", key_name.c_str());
                break;
            }
        }
    }

    if (use_default) {
        toggle_keys = {
            InGameOverlay::ToggleKey::SHIFT, InGameOverlay::ToggleKey::TAB
        };
    } else {
        toggle_keys = std::vector<InGameOverlay::ToggleKey>(keys_combo.begin(), keys_combo.end());
    }
}

void Steam_Overlay::parse_screenshot_key_combo()
{
    static const std::unordered_map<InGameOverlay::ToggleKey, std::string_view> KEYS_MAP {
        { InGameOverlay::ToggleKey::SHIFT, "shift" },
        { InGameOverlay::ToggleKey::CTRL,  "ctrl"  },
        { InGameOverlay::ToggleKey::ALT,   "alt"   },
        { InGameOverlay::ToggleKey::TAB,   "tab"   },
        { InGameOverlay::ToggleKey::F1,    "fn1"   },
        { InGameOverlay::ToggleKey::F2,    "fn2"   },
        { InGameOverlay::ToggleKey::F3,    "fn3"   },
        { InGameOverlay::ToggleKey::F4,    "fn4"   },
        { InGameOverlay::ToggleKey::F5,    "fn5"   },
        { InGameOverlay::ToggleKey::F6,    "fn6"   },
        { InGameOverlay::ToggleKey::F7,    "fn7"   },
        { InGameOverlay::ToggleKey::F8,    "fn8"   },
        { InGameOverlay::ToggleKey::F9,    "fn9"   },
        { InGameOverlay::ToggleKey::F10,   "fn10"  },
        { InGameOverlay::ToggleKey::F11,   "fn11"  },
        { InGameOverlay::ToggleKey::F12,   "fn12"  },
    };

    std::unordered_set<InGameOverlay::ToggleKey> keys_combo{};
    bool use_default = false;
    if (settings->overlay_screenshot_keys.empty()) {
        use_default = true;
    } else {
        for (const auto &key_name : settings->overlay_screenshot_keys) {
            auto key_it = std::find_if(KEYS_MAP.cbegin(), KEYS_MAP.cend(), [&key_name](decltype(*KEYS_MAP.cbegin()) const &item) {
                return common_helpers::str_cmp_insensitive(item.second, key_name);
            });
            if (KEYS_MAP.cend() != key_it) {
                keys_combo.insert(key_it->first);
            } else {
                use_default = true;
                PRINT_DEBUG("[X] Unknown screenshot key '%s', using default F12", key_name.c_str());
                break;
            }
        }
    }

    if (use_default) {
        screenshot_keys = {
            InGameOverlay::ToggleKey::F12
        };
    } else {
        screenshot_keys = std::vector<InGameOverlay::ToggleKey>(keys_combo.begin(), keys_combo.end());
    }
}

Steam_Overlay::Steam_Overlay(Settings* settings, Local_Storage *local_storage, SteamCallResults* callback_results, SteamCallBacks* callbacks, RunEveryRunCB* run_every_runcb, Networking* network, PlaytimeCounter* playtime_counter) :
    settings(settings),
    local_storage(local_storage),
    callback_results(callback_results),
    callbacks(callbacks),
    run_every_runcb(run_every_runcb),
    network(network),
    playtime_counter(playtime_counter),
    stats(Steam_Overlay_Stats(settings))
{
    // Custom settings live in the shared (global) settings folder only.
    if (local_storage) {
        popup_cfg::set_shared_settings_dir(local_storage->get_global_settings_path());
    }

    // don't even bother initializing the overlay
    if (settings->disable_overlay) return;

    renderer_hook_init_thread = common_helpers::KillableWorker(
        [this](void *){ return renderer_hook_proc(); },
        std::chrono::milliseconds(0),
        std::chrono::milliseconds(renderer_detector_polling_ms),
        [this] { return !setup_overlay_called; }
    );

    renderer_detector_delay_thread = common_helpers::KillableWorker(
        [this](void *){
            request_renderer_detector();
            renderer_hook_init_thread.start();
            return true;
        },
        std::chrono::milliseconds(settings->overlay_hook_delay_sec * 1000),
        std::chrono::milliseconds(0),
        [this] { return !setup_overlay_called; }
    );

    parse_key_combo();
    parse_screenshot_key_combo();
    strncpy(username_text, settings->get_local_name(), sizeof(username_text));

    // we need these copies to show the warning only once, then disable the flag
    // avoid manipulating settings->xxx
    this->warn_local_save =
        !settings->disable_overlay_warning_any && !settings->disable_overlay_warning_local_save && settings->overlay_warn_local_save;
    this->warn_bad_appid =
        !settings->disable_overlay_warning_any && !settings->disable_overlay_warning_bad_appid && settings->get_local_game_id().AppID() == 0;

    current_language = 0;
    const char *language = settings->get_overlay_language();

    show_user_info = settings->overlay_always_show_user_info;
    show_notification_history = settings->overlay_appearance.show_notification_history;
    show_achievements = settings->overlay_appearance.show_achievement_list;

    int i = 0;
    for (auto &lang : valid_languages) {
        if (common_helpers::str_cmp_insensitive(lang, language)) {
            current_language = i;
            break;
        }

        ++i;
    }

    this->network->setCallback(CALLBACK_ID_STEAM_MESSAGES, settings->get_local_steam_id(), &Steam_Overlay::overlay_networking_callback, this);
    this->run_every_runcb->add(&Steam_Overlay::overlay_run_callback, this);
}

Steam_Overlay::~Steam_Overlay()
{
    if (settings->disable_overlay) return;

    UnSetupOverlay();

    this->network->rmCallback(CALLBACK_ID_STEAM_MESSAGES, settings->get_local_steam_id(), &Steam_Overlay::overlay_networking_callback, this);
    this->run_every_runcb->remove(&Steam_Overlay::overlay_run_callback, this);
}

void Steam_Overlay::request_renderer_detector()
{
    PRINT_DEBUG_ENTRY();
    // request renderer detection
    InGameOverlay::DetectRenderer();
}

void Steam_Overlay::cleanup_renderer_hook()
{
    InGameOverlay::StopRendererDetection();
    InGameOverlay::FreeDetector();
}

bool Steam_Overlay::renderer_hook_proc()
{
    auto expiration_time = std::chrono::steady_clock::now() + std::chrono::seconds(settings->overlay_renderer_detector_timeout_sec);

    while (std::chrono::steady_clock::now() < expiration_time && InGameOverlay::DetectRenderer()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // exit on failure
    bool final_chance = InGameOverlay::DetectRenderer();
    // again check for 'setup_overlay_called' to be extra sure that the overlay wasn't deinitialized
    if (!setup_overlay_called || final_chance) {
        PRINT_DEBUG("failed to detect renderer, overlay was set up=%i",
            (int)setup_overlay_called
        );
        cleanup_renderer_hook();
        return true;
    }

    // do a one time initialization
    // std::lock_guard<std::recursive_mutex> lock(overlay_mutex);
    _renderer = InGameOverlay::GetDetectedRenderer();
    cleanup_renderer_hook();
    if (!_renderer) { // is this even possible?
        PRINT_DEBUG("renderer hook was null!");
        return true;
    }
    PRINT_DEBUG("got renderer hook %p for '%s'", _renderer, _renderer->GetLibraryName());

    // note: make sure to load all relevant strings before creating the font(s), otherwise some glyphs ranges will be missing
    load_achievements_data();
    load_audio();
    create_fonts();

    // setup renderer callbacks
    auto overlay_toggle_callback = [this]() { open_overlay_hook(true); };
    _renderer->OverlayProc = [this]() { overlay_render_proc(); };
    _renderer->OverlayHookReady = [this](InGameOverlay::OverlayHookState state) {
        PRINT_DEBUG("hook state changed to <%i>", (int)state);
        overlay_state_hook(state == InGameOverlay::OverlayHookState::Ready || state == InGameOverlay::OverlayHookState::Reset);
    };

    bool started = _renderer->StartHook(overlay_toggle_callback, toggle_keys.data(), (int)toggle_keys.size(), &fonts_atlas);
    PRINT_DEBUG("started renderer hook (result=%i)", (int)started);

    // Register screenshot callback
    _renderer->SetScreenshotCallback(&Steam_Overlay::on_screenshot_captured, this);

    // Wire up TriggerScreenshot API to use the overlay renderer
    get_steam_client()->steam_screenshots->overlay_take_screenshot = [this]() {
        if (_renderer) _renderer->TakeScreenshot(InGameOverlay::ScreenshotType_t::BeforeOverlay);
    };

    return true;
}

// note: make sure to load all relevant strings before creating the font(s), otherwise some glyphs ranges will be missing
void Steam_Overlay::create_fonts()
{
    PRINT_DEBUG_ENTRY();

    // disable rounding the texture height to the next power of two
    // see this: https://github.com/ocornut/imgui/blob/master/docs/FONTS.md#4-font-atlas-texture-fails-to-upload-to-gpu
    fonts_atlas.Flags |= ImFontAtlasFlags_NoPowerOfTwoHeight;

    float font_size = settings->overlay_appearance.font_size;
    float font_size_fps = settings->overlay_appearance.font_size_fps > 0.0f
        ? settings->overlay_appearance.font_size_fps
        : font_size;
    float font_size_ach_title = settings->overlay_appearance.font_size_ach_title > 0.0f
        ? settings->overlay_appearance.font_size_ach_title
        : font_size;
    float font_size_ach_desc = settings->overlay_appearance.font_size_ach_desc > 0.0f
        ? settings->overlay_appearance.font_size_ach_desc
        : font_size;

    font_cfg.FontDataOwnedByAtlas = false; // https://github.com/ocornut/imgui/blob/master/docs/FONTS.md#loading-font-data-from-memory
    font_cfg.PixelSnapH = true;
    font_cfg.OversampleH = 3;
    font_cfg.OversampleV = 2;
    font_cfg.SizePixels = font_size;
    // non-latin characters look ugly and squeezed without this horizontal spacing

    font_cfg.GlyphExtraAdvanceX = settings->overlay_appearance.font_glyph_extra_spacing_x;
    // font_cfg.GlyphExtraSpacing.x = settings->overlay_appearance.font_glyph_extra_spacing_x;
    // font_cfg.GlyphExtraSpacing.y = settings->overlay_appearance.font_glyph_extra_spacing_y;

    for (const auto &ach : achievements) {
        font_builder.AddText(ach.title.c_str());
        font_builder.AddText(ach.description.c_str());
    }
    for (int i = 0; i < TRANSLATION_NUMBER_OF_LANGUAGES; i++) {
        font_builder.AddText(translationChat[i]);
        font_builder.AddText(translationCopyId[i]);
        font_builder.AddText(translationTestAchievement[i]);
        font_builder.AddText(translationInvite[i]);
        font_builder.AddText(translationInviteAll[i]);
        font_builder.AddText(translationJoin[i]);
        font_builder.AddText(translationInvitedYouToJoinTheGame[i]);
        font_builder.AddText(translationAccept[i]);
        font_builder.AddText(translationRefuse[i]);
        font_builder.AddText(translationSend[i]);
        font_builder.AddText(translationUserPlaying[i]);
        font_builder.AddText(translationTotalTime[i]);
        font_builder.AddText(translationTotalTimeText[i]);
        font_builder.AddText(translationRenderer[i]);
        font_builder.AddText(translationShowAchievements[i]);
        font_builder.AddText(translationSettings[i]);
        font_builder.AddText(translationHistory[i]);
		font_builder.AddText(translationScreenshots[i]);
        font_builder.AddText(translationFriends[i]);
        font_builder.AddText(translationNoNotification[i]);
        font_builder.AddText(translationClearAll[i]);
        font_builder.AddText(translationHistoryChat[i]);
        font_builder.AddText(translationHistoryInvite[i]);
        font_builder.AddText(translationHistoryAchievement[i]);
        font_builder.AddText(translationHistoryProgress[i]);
        font_builder.AddText(translationHistoryAutoInvite[i]);
        font_builder.AddText(translationHistoryScreenshot[i]);
        font_builder.AddText(translationAchievementWindow[i]);
        font_builder.AddText(translationListOfAchievements[i]);
        font_builder.AddText(translationAchievements[i]);
        font_builder.AddText(translationHiddenAchievement[i]);
        font_builder.AddText(translationShow[i]);
        font_builder.AddText(translationAchievedOn[i]);
        font_builder.AddText(translationUnlocked[i]);
        font_builder.AddText(translationNoUnlockedAchievements[i]);
        font_builder.AddText(translationLocked[i]);
        font_builder.AddText(translationAllAchievementsUnlocked[i]);
        font_builder.AddText(translationNotAchieved[i]);
        font_builder.AddText(translationGlobalSettingsWindow[i]);
        font_builder.AddText(translationGlobalSettingsWindowDescription[i]);
        font_builder.AddText(translationUsername[i]);
        font_builder.AddText(translationLanguage[i]);
        font_builder.AddText(translationSelectedLanguage[i]);
        font_builder.AddText(translationRestartTheGameToApply[i]);
        font_builder.AddText(translationSave[i]);
        font_builder.AddText(translationWarning[i]);
        font_builder.AddText(translationWarningDescription_badAppid[i]);
        font_builder.AddText(translationWarningDescription_localSave[i]);
        font_builder.AddText(translationSteamOverlayURL[i]);
        font_builder.AddText(translationClose[i]);
        font_builder.AddText(translationPlaying[i]);
		font_builder.AddText(translationScreenshotSaved[i]);
		font_builder.AddText(translationUnpinAll[i]);
		font_builder.AddText(translationDeleteSelected[i]);
		font_builder.AddText(translationOpenFolder[i]);
		font_builder.AddText(translationNoScreenshotsYet[i]);
		font_builder.AddText(translationDelete[i]);
		font_builder.AddText(translationScreenshotPreview[i]);
		font_builder.AddText(translationPrev[i]);
		font_builder.AddText(translationPin[i]);
		font_builder.AddText(translationCrop[i]);
		font_builder.AddText(translationNext[i]);
		font_builder.AddText(translationDeleteThisScreenshot[i]);
		font_builder.AddText(translationDeleteAllScelectedScreenshots[i]);
		font_builder.AddText(translationYes[i]);
		font_builder.AddText(translationNo[i]);
		font_builder.AddText(translationConfirmDelete[i]);
		font_builder.AddText(translationConfirm[i]);
		font_builder.AddText(translationCancel[i]);
		font_builder.AddText(translationPinnedScreenshots[i]);
		font_builder.AddText(translationOpacity[i]);
        font_builder.AddText(translationAutoAcceptFriendInvite[i]);
        font_builder.AddText(translationFpsCheckbox[i]);
        font_builder.AddText(translationFpsDisplay[i]);
        font_builder.AddText(translationFrametimeCheckbox[i]);
        font_builder.AddText(translationFrametimeDisplay[i]);
        font_builder.AddText(translationFrametimeUnitDisplay[i]);
        font_builder.AddText(translationPlaytimeCheckbox[i]);
        font_builder.AddText(translationPlaytimeDisplay[i]);
    }
    // glyphs for the popup settings panel / exit button / preview (Phase 1)
    font_builder.AddText("ポップアップ設定表示位置左上右左下右通知サウンドデフォルト（今までの音）なし無音試聴一覧を更新音量表示時間秒透明度不透明大きさプレビュー：トロフィー名を獲得しました！は自動で保存されますゲームを終了するデザインオービタル・リングスマホ通知風ライトダークアニメーションスライドフェード拡大一段目の縦位置背景の透過率");
    font_builder.AddText("フォント設定上段下段の文字サイズ上下位置リセットオービタル色相をデザインごとに保存されます現在");
    font_builder.AddText("隠しトロフィークリックで表示最近まだありません進捗へ最近へ");
    font_builder.AddText("トロフィー画像リアルゲームアイコンフラットファンタジーメダル六角バッヂロゼット盾描画カップ");
    // glyphs for trophy metadata descriptions (shared trophy_metadata/<appid>.json)
    for (const auto &kv : popup_cfg::trophy_metadata(settings->get_local_game_id().AppID())) {
        if (!kv.second.description.empty()) font_builder.AddText(kv.second.description.c_str());
    }
    // glyphs for the Shift+Tab home UI (2026-12-25 redesign)
    font_builder.AddText("トロフィー達成率獲得ゴールドシルバーブロンズあと少しで取れるコントローラー振動マスターその他戻る実績一覧進捗順プレイ時間セッション累計閉じる基本現在のデザインごとに保存されます強さ最小持続時間触覚の変更は再起動なしで反映されます共通フォルダウィンドウの透過度言語表示非常時メーター通知履歴ユーザー情報フレンドスクリーンショット全体設定テストコピー年月日月火水木金土残り未獲得隠し実績を表示全体の不透明度Escキー・マウスの戻るボタンで戻ります設定ファイルは共通フォルダ（GSE Saves/settings）に保存されます音声ファイルは共通フォルダのnotification_soundsに入れてください振動設定は共通フォルダのrumble_*.txtに保存されます—‹›　えせどみん切暗替済軌道");
    for (const auto &sound_name : popup_cfg::scan_sounds()) {
        font_builder.AddText(sound_name.c_str());
    }
    font_builder.AddRanges(fonts_atlas.GetGlyphRangesDefault());

    font_builder.BuildRanges(&ranges);
    font_cfg.GlyphRanges = ranges.Data;

    auto add_overlay_font = [this](float size, const std::string &custom_font = "") {
        font_cfg.SizePixels = size;
        font_cfg.MergeMode = false;

        const std::string &font_path = custom_font.empty() ? settings->overlay_appearance.font_override : custom_font;
        ImFont *font = nullptr;
        if (font_path.size()) {
            font = fonts_atlas.AddFontFromFileTTF(font_path.c_str(), size, &font_cfg);
            if (font) {
                font_cfg.MergeMode = true; // merge next font into the custom font
            }
        }

        // note: base85 compressed arrays caused a compiler heap allocation error, regular compression is more guaranteed
        ImFont *fallback_font = fonts_atlas.AddFontFromMemoryCompressedTTF(unifont_compressed_data, unifont_compressed_size, size, &font_cfg);
        return font ? font : fallback_font;
    };

    font_notif = font_default = add_overlay_font(font_size);
    font_fps = add_overlay_font(font_size_fps);
    font_ach_title = add_overlay_font(font_size_ach_title, settings->overlay_appearance.font_override_ach_title);
    font_ach_desc = add_overlay_font(font_size_ach_desc, settings->overlay_appearance.font_override_ach_desc);
    stats.font = font_fps;

    bool res = fonts_atlas.IsBuilt();
    PRINT_DEBUG("isbuilt fonts atlas (result=%i)", (int)res);

    reset_LastError();
}

void Steam_Overlay::load_audio()
{
    PRINT_DEBUG_ENTRY();

    for (auto &kv : wav_files) {
        std::string file_path{};
        unsigned int file_size{};

        // try local location first, then try global location
        for (const auto &settings_path : { Local_Storage::get_game_settings_path(), local_storage->get_global_settings_path() }) {
            file_path = settings_path + Steam_Overlay::ACH_SOUNDS_FOLDER + PATH_SEPARATOR + kv.first;
            file_size = file_size_(file_path);
            if (file_size) break;
        }

        kv.second.clear();
        if (file_size) {
            kv.second.assign(file_size + 1, 0); // +1 because this will be treated as a null-terminated string later
            int read = Local_Storage::get_file_data(file_path, (char *)&kv.second[0], file_size);
            if (read <= 0) kv.second.clear();
            PRINT_DEBUG("loaded '%s' (read %i/%u bytes)", file_path.c_str(), read, file_size);
        }
    }
}

void Steam_Overlay::load_achievements_data()
{
    PRINT_DEBUG_ENTRY();
    std::lock_guard<std::recursive_mutex> lock(global_mutex);

    Steam_User_Stats* steamUserStats = get_steam_client()->steam_user_stats;
    uint32 achievements_num = steamUserStats->GetNumAchievements();
    for (uint32 i = 0; i < achievements_num; ++i) {
        Overlay_Achievement ach{};
        ach.name = steamUserStats->GetAchievementName(i);
        ach.title = steamUserStats->GetAchievementDisplayAttribute(ach.name.c_str(), "name");
        ach.description = steamUserStats->GetAchievementDisplayAttribute(ach.name.c_str(), "desc");

        const char *hidden = steamUserStats->GetAchievementDisplayAttribute(ach.name.c_str(), "hidden");
        ach.hidden = hidden && hidden[0] == '1';

        ach.unlock_percentage = static_cast<float>(
            steamUserStats->GetAchievementUnlockPercentage(ach.name.c_str()));

        bool achieved = false;
        uint32 unlock_time = 0;
        if (steamUserStats->GetAchievementAndUnlockTime(ach.name.c_str(), &achieved, &unlock_time)) {
            ach.achieved = achieved;
            ach.unlock_time = unlock_time;
        } else {
            ach.achieved = false;
            ach.unlock_time = 0;
        }

        float pnMinProgress = 0, pnMaxProgress = 0;
        if (steamUserStats->GetAchievementProgressLimits(ach.name.c_str(), &pnMinProgress, &pnMaxProgress)) {
            ach.progress = (uint32)pnMinProgress;
            ach.max_progress = (uint32)pnMaxProgress;
        }

        if (ach.icon == nullptr) {
            ach.icon = _renderer->CreateResource();
        }
        if (ach.icon_gray == nullptr) {
            ach.icon_gray = _renderer->CreateResource();
        }

        achievements.emplace_back(ach);

        if (!setup_overlay_called) return;
    }

    PRINT_DEBUG("count=%u, loaded=%zu", achievements_num, achievements.size());

}

// called initially and when window size is updated
void Steam_Overlay::overlay_state_hook(bool ready)
{
    PRINT_DEBUG("%i", (int)ready);

    // NOTE usage of local objects here cause an exception when this is called with false state
    // the reason is that by the time this hook is called, the object may have been already destructed
    // this is why we use global mutex
    // TODO this also doesn't seem right, no idea why it happens though
    // NOTE after initializing the renderer detector on another thread this was solved
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);
    if (!setup_overlay_called) return;

    is_ready = ready;

    if (ready) {
        // Antichamber may crash here because ImGui Context is null!, no idea why
        bool not_yet = false;
        if (ImGui::GetCurrentContext() && late_init_imgui.compare_exchange_weak(not_yet, true)) {
            PRINT_DEBUG("late init ImGui");

            ImGuiIO &io = ImGui::GetIO();
            // disable loading the default ini file
            io.IniFilename = NULL;

            ImGuiStyle &style = ImGui::GetStyle();
            // Disable round window
            style.WindowRounding = 0.0;
        }
    }
}

// called when the user presses SHIFT + TAB
bool Steam_Overlay::open_overlay_hook(bool toggle)
{
    if (toggle) {
        ShowOverlay(!show_overlay);
    }

    return show_overlay;
}

void Steam_Overlay::allow_renderer_frame_processing(bool state, bool cleaning_up_overlay)
{
    // this is very important internally it calls the necessary fuctions
    // to properly update ImGui window size on the next overlay_render_proc() call

    if (state) {
        auto new_val = ++renderer_frame_processing_requests;
        if (new_val == 1) { // only take an action on first request
            // allow internal frmae processing
            _renderer->HideOverlayInputs(false);
            PRINT_DEBUG("enabled frame processing (count=%u)", new_val);
        }
    } else {
        if (renderer_frame_processing_requests > 0) {
            auto new_val = --renderer_frame_processing_requests;
            if (!new_val || cleaning_up_overlay) { // only take an action when the requests reach 0 or by force
                _renderer->HideOverlayInputs(true);
                PRINT_DEBUG("disabled frame processing (count=%u, force=%i)", new_val, (int)cleaning_up_overlay);
            }
        }
    }
}

void Steam_Overlay::obscure_game_input(bool state) {
    if (state) {
        auto new_val = ++obscure_cursor_requests;
        if (new_val == 1) { // only take an action on first request
            ImGuiIO &io = ImGui::GetIO();
            // force draw the cursor, otherwise games like Truberbrook will not have an overlay cursor
            io.MouseDrawCursor = state;
            // not necessary, just to be sure
            io.WantCaptureMouse = state;
            // not necessary, just to be sure
            io.WantCaptureKeyboard = state;

            // clip the cursor
            _renderer->HideAppInputs(true);
            PRINT_DEBUG("obscured app input (count=%u)", new_val);
        }
    } else {
        if (obscure_cursor_requests > 0) {
            auto new_val = --obscure_cursor_requests;
            if (!new_val) { // only take an action when the requests reach 0
                ImGuiIO &io = ImGui::GetIO();
                // force draw the cursor, otherwise games like Truberbrook will not have an overlay cursor
                io.MouseDrawCursor = state;
                // not necessary, just to be sure
                io.WantCaptureMouse = state;
                // not necessary, just to be sure
                io.WantCaptureKeyboard = state;

                // restore the old cursor
                _renderer->HideAppInputs(false);
                PRINT_DEBUG("restored app input (count=%u)", new_val);
            }
        }
    }
}

void Steam_Overlay::notify_sound_user_invite(friend_window_state& friend_state)
{
    if (settings->disable_overlay_friend_notification) return;

    if (!(friend_state.window_state & window_state_show)) {
        friend_state.window_state |= window_state_need_attention;
#ifdef __WINDOWS__
        auto wav_data = wav_files.find("overlay_friend_notification.wav");
        if (wav_files.end() != wav_data && wav_data->second.size()) {
            PlaySoundA((LPCSTR)&wav_data->second[0], NULL, SND_ASYNC | SND_MEMORY);
        } else {
            PlaySoundA((LPCSTR)notif_invite_wav, NULL, SND_ASYNC | SND_MEMORY);
        }
#endif
    }
}

void Steam_Overlay::notify_sound_user_achievement()
{
    if (settings->disable_overlay_achievement_notification) return;

    popup_cfg::ensure_loaded(settings);
    auto wav_data = wav_files.find("overlay_achievement_notification.wav");
    const std::vector<char> *default_data =
        (wav_files.end() != wav_data && wav_data->second.size()) ? &wav_data->second : nullptr;
    popup_cfg::play_selected(default_data);
}

void Steam_Overlay::notify_sound_auto_accept_friend_invite()
{
#ifdef __WINDOWS__
    auto wav_data = wav_files.find("overlay_friend_notification.wav");
    if (wav_files.end() != wav_data && wav_data->second.size()) {
        PlaySoundA((LPCSTR)&wav_data->second[0], NULL, SND_ASYNC | SND_MEMORY);
    } else {
        PlaySoundA((LPCSTR)notif_invite_wav, NULL, SND_ASYNC | SND_MEMORY);
    }
#endif
}

int find_free_id(std::vector<int> &ids, int base)
{
    std::sort(ids.begin(), ids.end());

    int id = base;
    for (auto i : ids)
    {
        if (id < i)
            break;
        id = i + 1;
    }

    return id > (base+max_window_id) ? 0 : id;
}

int find_free_friend_id(const std::map<Friend, friend_window_state, Friend_Less> &friend_windows)
{
    std::vector<int> ids{};
    ids.reserve(friend_windows.size());

    std::for_each(friend_windows.begin(), friend_windows.end(), [&ids](std::pair<Friend const, friend_window_state> const& i)
    {
        ids.emplace_back(i.second.id);
    });

    return find_free_id(ids, base_friend_window_id);
}

int find_free_notification_id(std::vector<Notification> const& notifications)
{
    std::vector<int> ids{};
    ids.reserve(notifications.size());

    std::for_each(notifications.begin(), notifications.end(), [&ids](Notification const& i)
    {
        ids.emplace_back(i.id);
    });


    return find_free_id(ids, base_friend_window_id);
}

bool Steam_Overlay::submit_notification(
    notification_type type,
    const std::string &msg,
    std::pair<const Friend, friend_window_state> *frd,
    Overlay_Achievement *ach)
{
    PRINT_DEBUG("%i", (int)type);
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);
    if (!Ready()) return false;

    int id = find_free_notification_id(notifications);
    if (id == 0) {
        PRINT_DEBUG("error no free id to create a notification window");
        return false;
    }

    Notification notif{};
    notif.start_time = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch());
    notif.id = id;
    notif.type = (uint8)type;
    notif.message = msg;
    notif.frd = frd;
    if (ach) notif.ach = *ach;

    notifications.emplace_back(notif);
    allow_renderer_frame_processing(true);
    // uncomment this block to obscure cursor input and steal focus for these specific notifications
    switch (type) {
        // we want to steal focus for these ones
        case notification_type::invite:
            obscure_game_input(true);
        break;

        // not effective
        case notification_type::achievement_progress:
        case notification_type::achievement:
        case notification_type::auto_accept_invite:
        case notification_type::message:
        case notification_type::screenshot:
            // nothing
        break;

        default:
            PRINT_DEBUG("error unhandled type %i", (int)type);
        break;
    }

    return true;
}

void Steam_Overlay::add_chat_message_notification(std::string const &message)
{
    if (settings->disable_overlay_friend_notification) return;

    PRINT_DEBUG("'%s'", message.c_str());
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);

    submit_notification(notification_type::message, message);
}

void Steam_Overlay::show_test_achievement()
{
    PRINT_DEBUG_ENTRY();
    Overlay_Achievement ach{};
    ach.title = translationTestAchievement[current_language];
    ach.description = "~~~ " + ach.title + " ~~~";
    ach.achieved = true;

    // random add icon
    if (achievements.size()) {
        size_t rand_idx = common_helpers::rand_number(achievements.size() - 1);
        auto &rand_ach = achievements[rand_idx];
        bool achieved = rand_idx < (achievements.size() / 2);
        // force upload to GPU if the pagination is request-based
        try_load_ach_icon(rand_ach, achieved, settings->paginated_achievements_icons == 0);
        ach.icon = rand_ach.icon;
        ach.icon_gray = rand_ach.icon_gray;
    }

    // randomly add progress
    bool for_progress = false;
    if (common_helpers::rand_number(1000) % 4 == 0) {
        for_progress = true;
        uint32 progress = (uint32)(common_helpers::rand_number(500) / 10 + 50); // [50, 100]
        ach.max_progress = 100;
        ach.progress = progress;
        ach.achieved = false;
    } else if (common_helpers::rand_number(1000) % 2) {
        ach.unlock_percentage = 1.0f;
    }

    post_achievement_notification(ach, for_progress);
    // sound is now played when notification is actually shown (delayed with queue)
}

void Steam_Overlay::build_friend_context_menu(Friend const& frd, friend_window_state& state)
{
    if (ImGui::BeginPopupContextItem("Friends_ContextMenu", 1)) {
        // this is set to true if any button was clicked
        // otherwise, after clicking any button, the menu will be persistent
        bool close_popup = false;

        // user clicked on "chat"
        if (ImGui::Button(translationChat[current_language])) {
            close_popup = true;
            state.window_state |= window_state_show;
        }
        // user clicked on "copy id" on a friend
        if (ImGui::Button(translationCopyId[current_language])) {
            close_popup = true;
            auto friend_id_str = std::to_string(frd.id());
            ImGui::SetClipboardText(friend_id_str.c_str());
        }
        // If we have the same appid, activate the invite/join buttons
        if (settings->get_local_game_id().AppID() == frd.appid()) {
            // user clicked on "invite to game"
            std::string translationInvite_tmp(translationInvite[current_language]);
            translationInvite_tmp.append("##PopupInviteToGame");
            if (i_have_lobby && ImGui::Button(translationInvite_tmp.c_str())) {
                close_popup = true;
                state.window_state |= window_state_invite;
                has_friend_action.push(frd);
            }

            // user clicked on "accept game invite"
            std::string translationJoin_tmp(translationJoin[current_language]);
            translationJoin_tmp.append("##PopupAcceptInvite");
            if (state.joinable && ImGui::Button(translationJoin_tmp.c_str())) {
                close_popup = true;
                // don't bother adding this friend if the button "invite all" was clicked
                // we will send them the invitation later in Steam_Overlay::steam_run_callback()
                if (!invite_all_friends_clicked) {
                    state.window_state |= window_state_join;
                    has_friend_action.push(frd);
                }
            }
        }

        if (close_popup || invite_all_friends_clicked) {
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
}

void Steam_Overlay::build_friend_window(Friend const& frd, friend_window_state& state)
{
    if (!(state.window_state & window_state_show))
        return;

    bool show = true;
    bool send_chat_msg = false;

    float width = ImGui::CalcTextSize("AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA").x;

    if (state.window_state & window_state_need_attention && ImGui::IsWindowFocused()) {
        state.window_state &= ~window_state_need_attention;
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2{ width, ImGui::GetFontSize()*8 + ImGui::GetFrameHeightWithSpacing()*4 },
        ImVec2{ std::numeric_limits<float>::max() , std::numeric_limits<float>::max() });

    ImGui::SetNextWindowBgAlpha(1.0f);
    // Window id is after the ###, the window title is the friend name
    std::string friend_window_id = std::move("###" + std::to_string(state.id));
    if (ImGui::Begin((state.window_title + friend_window_id).c_str(), &show)) {
        if (state.window_state & window_state_need_attention && ImGui::IsWindowFocused()) {
            state.window_state &= ~window_state_need_attention;
        }

        // Fill this with the chat box and maybe the invitation
        if (state.window_state & (window_state_lobby_invite | window_state_rich_invite)) {
            ImGui::LabelText("##label", translationInvitedYouToJoinTheGame[current_language], frd.name().c_str(), frd.appid());
            ImGui::SameLine();
            if (ImGui::Button(translationAccept[current_language])) {
                state.window_state |= window_state_join;
                this->has_friend_action.push(frd);
            }

            ImGui::SameLine();
            if (ImGui::Button(translationRefuse[current_language])) {
                state.window_state &= ~(window_state_lobby_invite | window_state_rich_invite);
            }
        }

        ImGui::InputTextMultiline("##chat_history", &state.chat_history[0], state.chat_history.length(), { -1.0f, -2.0f * ImGui::GetFontSize() }, ImGuiInputTextFlags_ReadOnly);
        // TODO: Fix the layout of the chat line + send button.
        // It should be like this: chat input should fill the window size minus send button size (button size is fixed)
        // |------------------------------|
        // | /--------------------------\ |
        // | |                          | |
        // | |       chat history       | |
        // | |                          | |
        // | \--------------------------/ |
        // | [____chat line______] [send] |
        // |------------------------------|
        //
        // And it is like this
        // |------------------------------|
        // | /--------------------------\ |
        // | |                          | |
        // | |       chat history       | |
        // | |                          | |
        // | \--------------------------/ |
        // | [__chat line__] [send]       |
        // |------------------------------|
        float wnd_width = ImGui::GetContentRegionAvail().x;
        ImGuiStyle &style = ImGui::GetStyle();
        wnd_width -= ImGui::CalcTextSize(translationSend[current_language]).x + style.FramePadding.x * 2 + style.ItemSpacing.x + 1;

        uint64_t frd_id = frd.id();
        ImGui::PushID((const char *)&frd_id, (const char *)&frd_id + sizeof(frd_id));
        ImGui::PushItemWidth(wnd_width);

        if (ImGui::InputText("##chat_line", state.chat_input, max_chat_len, ImGuiInputTextFlags_EnterReturnsTrue)) {
            send_chat_msg = true;
            ImGui::SetKeyboardFocusHere(-1);
        }

        ImGui::PopItemWidth();
        ImGui::PopID();

        ImGui::SameLine();

        if (ImGui::Button(translationSend[current_language])) {
            send_chat_msg = true;
        }

        if (send_chat_msg) {
            if (!(state.window_state & window_state_send_message)) {
                has_friend_action.push(frd);
                state.window_state |= window_state_send_message;
            }
        }
    }

    // User closed the friend window
    if (!show) {
        state.window_state &= ~window_state_show;
    }

    ImGui::End();
}


std::chrono::milliseconds Steam_Overlay::get_notification_duration(notification_type type)
{
    switch (type)
    {
    case notification_type::message:
        return std::chrono::milliseconds(settings->overlay_appearance.notification_duration_chat);

    case notification_type::invite:
        return std::chrono::milliseconds(settings->overlay_appearance.notification_duration_invitation);

    case notification_type::achievement:
        popup_cfg::ensure_loaded(settings);
        return std::chrono::milliseconds((long long)(popup_cfg::get().duration_sec * 1000.0f));

    case notification_type::achievement_progress:
        return std::chrono::milliseconds(settings->overlay_appearance.notification_duration_progress);

    case notification_type::auto_accept_invite:
        return Notification::default_show_time;

    case notification_type::screenshot:
        return std::chrono::milliseconds(settings->overlay_appearance.notification_duration_screenshot);
    }

    PRINT_DEBUG("ERROR unhandled type %i", (int)type);
    return Notification::default_show_time;
}

// set the position of the next notification
void Steam_Overlay::set_next_notification_pos(std::pair<float, float> scrn_size, std::chrono::milliseconds elapsed, std::chrono::milliseconds duration, const Notification &noti, struct NotificationsCoords &coords)
{
    const float scrn_width = scrn_size.first;
    const float scrn_height = scrn_size.second;

    auto &global_style = ImGui::GetStyle();
    const float padding_all_sides = 2 * (global_style.WindowPadding.y + global_style.WindowPadding.x);

    float noti_width = scrn_width * Notification::width_percent;
    const bool is_ach_noti = (notification_type)noti.type == notification_type::achievement;
    popup_cfg::ensure_loaded(settings);
    const float hud_scale = (scrn_width / 1768.0f) * popup_cfg::get().scale;
    if (is_ach_noti) noti_width = 540.0f * hud_scale;
    const float msg_height = ImGui::CalcTextSize(
        noti.message.c_str(),
        noti.message.c_str() + noti.message.size(),
        false,
        noti_width - padding_all_sides - global_style.ItemSpacing.x
    ).y;
    float noti_height = msg_height;

    // get the required position
    Overlay_Appearance::NotificationPosition pos = Overlay_Appearance::default_pos;
    switch ((notification_type)noti.type) {
    case notification_type::achievement_progress:
    case notification_type::achievement: {
        // popup position from the Shift+Tab settings panel (defaults to ach_earned_pos)
        switch (popup_cfg::get().position) {
            case 0: pos = Overlay_Appearance::NotificationPosition::top_left; break;
            case 2: pos = Overlay_Appearance::NotificationPosition::bot_left; break;
            case 3: pos = Overlay_Appearance::NotificationPosition::bot_right; break;
            default: pos = Overlay_Appearance::NotificationPosition::top_right; break;
        }

        const auto &ach = noti.ach.value();
        const float ach_text_width = noti_width - padding_all_sides - global_style.ItemSpacing.x - settings->overlay_appearance.icon_size;
        ImGui::PushFont(font_ach_title);
        float new_msg_height = ImGui::CalcTextSize(
            ach.title.c_str(),
            ach.title.c_str() + ach.title.size(),
            false,
            ach_text_width
        ).y;
        ImGui::PopFont();
        if (ach.description.size()) {
            ImGui::PushFont(font_ach_desc);
            new_msg_height += global_style.ItemSpacing.y + ImGui::CalcTextSize(
                ach.description.c_str(),
                ach.description.c_str() + ach.description.size(),
                false,
                ach_text_width
            ).y;
            ImGui::PopFont();
        }
        const float new_noti_height = new_msg_height;

        float biggest_noti_height = settings->overlay_appearance.icon_size;
        if (biggest_noti_height < new_noti_height) biggest_noti_height = new_noti_height;

        // Account for table cell padding: the row needs (icon/text height) + 2*CP,
        // but the window border clips the bottom CP.  3*CP covers both cell
        // padding directions AND the border inset so the spacing is symmetric.
        noti_height = biggest_noti_height + 3.0f * global_style.CellPadding.y;

        if ((notification_type)noti.type == notification_type::achievement_progress) {
            if (!noti.ach.value().achieved && noti.ach.value().max_progress > 0) {
                noti_height += settings->overlay_appearance.font_size + global_style.WindowPadding.y;
            }
        }
    }
    break;

    // case notification_type::invite: pos = settings->overlay_appearance.invite_pos; break;
    case notification_type::invite: {
        pos = settings->overlay_appearance.invite_pos;
        const float msg_height = ImGui::CalcTextSize(
            noti.message.c_str(),
            noti.message.c_str() + noti.message.size(),
            false,
            noti_width - padding_all_sides - global_style.ItemSpacing.x
        ).y;
        noti_height = msg_height + settings->overlay_appearance.font_size + global_style.WindowPadding.y;
    }
    break;
    case notification_type::message: pos = settings->overlay_appearance.chat_msg_pos; break;
    default: PRINT_DEBUG("ERROR: unhandled notification type %i", (int)noti.type); break;
    }
    // add some y padding for niceness
    noti_height += 2 * global_style.WindowPadding.y;
    if (is_ach_noti) noti_height = 104.0f * hud_scale;

    // 0 on the y-axis is top, 0 on the x-axis is left
    float x = 0.0f;
    float y = 0.0f;
    float animate_size = 0.0f;
    // Phase 2: fade/zoom/none replace the slide offset for achievement popups
    const bool ach_custom_anim = is_ach_noti && popup_cfg::get().animation != 0;
    auto slide_factor = [&]() -> float {
        return ach_custom_anim ? 0.0f : animate_factor(elapsed, duration);
    };
    const float margin_y = settings->overlay_appearance.notification_margin_y;
    const float margin_x = settings->overlay_appearance.notification_margin_x;

    switch (pos) {
    // top
    case Overlay_Appearance::NotificationPosition::top_left:
        animate_size = slide_factor() * noti_width;
        x = margin_x - animate_size;
        y = coords.top_left.second + margin_y;
        coords.top_left.second = y + noti_height;
    break;
    case Overlay_Appearance::NotificationPosition::top_center:
        animate_size = slide_factor() * noti_height;
        x = (scrn_width / 2) - (noti_width / 2);
        y = coords.top_center.second + margin_y - animate_size;
        coords.top_center.second = y + noti_height;
    break;
    case Overlay_Appearance::NotificationPosition::top_right:
        animate_size = slide_factor() * noti_width;
        x = (scrn_width - noti_width - margin_x) + animate_size;
        y = coords.top_right.second + margin_y;
        coords.top_right.second = y + noti_height;
    break;

    // bot
    case Overlay_Appearance::NotificationPosition::bot_left:
        animate_size = slide_factor() * noti_width;
        x = margin_x - animate_size;
        y = scrn_height - coords.bot_left.second - margin_y - noti_height;
        coords.bot_left.second = scrn_height - y;
    break;
    case Overlay_Appearance::NotificationPosition::bot_center:
        animate_size = slide_factor() * noti_height;
        x = (scrn_width / 2) - (noti_width / 2);
        y = scrn_height - coords.bot_center.second - margin_y - noti_height + animate_size;
        coords.bot_center.second = scrn_height - y;
    break;
    case Overlay_Appearance::NotificationPosition::bot_right:
        animate_size = slide_factor() * noti_width;
        x = (scrn_width - noti_width - margin_x) + animate_size;
        y = scrn_height - coords.bot_right.second - margin_y - noti_height;
        coords.bot_right.second = scrn_height - y;
    break;

    default: /* satisfy compiler warning */ break;
    }

    ImGui::SetNextWindowPos(ImVec2( x, y ));
    ImGui::SetNextWindowSize(ImVec2(noti_width, noti_height), ImGuiCond_Always);
}

float Steam_Overlay::animate_factor(std::chrono::milliseconds elapsed, std::chrono::milliseconds duration)
{
    if (settings->overlay_appearance.notification_animation <= 0) return 0.0f; // no animation

    std::chrono::milliseconds animation_duration(settings->overlay_appearance.notification_animation);
    // PRINT_DEBUG("ELAPSED %u/%u/%u", (uint32)elapsed.count(), (uint32)duration.count(), (uint32)animation_duration.count());

    float factor = 0.0f;
    if (elapsed < animation_duration) { // sliding in
        factor = 1.0f - (static_cast<float>(elapsed.count()) / animation_duration.count());
        // PRINT_DEBUG("SHOW FACTOR %f", factor);
    } else {
        // time between sliding in/out animation
        // here we add the animation duration because we want to count after the animation
        // if we have 1 sec animation & 2 sec show time:
        //   the duration will start at < 1 sec during the initial animation
        //   after the animation (1 sec), the duration will be >= 1 sec
        //   but since we want 2 sec show time, the duration must last 3 sec
        auto steady_time = animation_duration + duration;
        if (elapsed > steady_time) {
            factor = static_cast<float>((elapsed - steady_time).count()) / animation_duration.count();
            // PRINT_DEBUG("HIDE FACTOR %f", factor);
        }
    }

    return factor;
}

void Steam_Overlay::add_ach_progressbar(const Overlay_Achievement &ach)
{
    if (!ach.achieved && ach.max_progress > 0) {
        char buf[32]{};
        sprintf(buf, "%u/%u", ach.progress, ach.max_progress);
        ImGui::ProgressBar((float)ach.progress / ach.max_progress, { -1 , settings->overlay_appearance.font_size }, buf);
    }
}

ImVec4 Steam_Overlay::get_notification_bg_rgba_safe()
{
    if (settings->overlay_appearance.notification_r >= 0 &&
        settings->overlay_appearance.notification_g >= 0 &&
        settings->overlay_appearance.notification_b >= 0 &&
        settings->overlay_appearance.notification_a >= 0)
    {
        return ImVec4(
            settings->overlay_appearance.notification_r,
            settings->overlay_appearance.notification_g,
            settings->overlay_appearance.notification_b,
            settings->overlay_appearance.notification_a
        );
    }

    // fallback to dark-gray background
    return ImVec4(
        0.12f,
        0.14f,
        0.21f,
        1.0f
    );
}

void Steam_Overlay::build_notifications(float width, float height)
{
    auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch());
    std::queue<Friend> friend_actions_temp{};

    ImGui::PushFont(font_notif);
    // Add window rounding
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, settings->overlay_appearance.notification_rounding);

    NotificationsCoords coords{};
    for (auto it = notifications.begin(); it != notifications.end(); ++it) {
        auto noti_duration = get_notification_duration((notification_type)it->type);
        if (noti_duration.count() <= 0) {
            it->expired = true;
            continue;
        }

        // Phase 2: effective entrance/exit animation length for this notification.
        // Slide keeps the configured value; fade/zoom get a minimum so they are
        // visible even if the config animation is 0; none has no extra time.
        popup_cfg::ensure_loaded(settings);
        const bool is_ach_type = (notification_type)it->type == notification_type::achievement;
        long long eff_anim_ms = settings->overlay_appearance.notification_animation;
        if (is_ach_type && popup_cfg::get().animation == 3) {
            eff_anim_ms = 0;
        } else if (is_ach_type && popup_cfg::get().animation != 0 && eff_anim_ms < 300) {
            eff_anim_ms = 300;
        }
        // *2 for entrance & exit animation
        auto total_allowed_duration = noti_duration + std::chrono::milliseconds(eff_anim_ms * 2);
        auto elapsed_notif = now - it->start_time;
        if (elapsed_notif > total_allowed_duration) {
            it->expired = true;
            continue;
        }

        float settings_noti_alpha = settings->overlay_appearance.notification_a >= 0.0f && settings->overlay_appearance.notification_a <= 1.0f
            ? settings->overlay_appearance.notification_a
            : 1.0f;
        // Phase 2: popup opacity is background-only (applied in the design
        // drawing), so it no longer fades the whole notification here.

        const bool is_rare_achievement =
            (notification_type)it->type == notification_type::achievement &&
            it->ach.has_value() &&
            it->ach->unlock_percentage >= 0.0f &&
            it->ach->unlock_percentage <= 10.0f;
        const bool is_achievement =
            (notification_type)it->type == notification_type::achievement;

        // Phase 2: fade / zoom entrance+exit factors (achievement popups only;
        // progress notifications keep the existing slide behavior).
        float popup_anim_alpha = 1.0f;
        float popup_zoom = 1.0f;
        if (is_achievement && popup_cfg::get().animation != 0 && eff_anim_ms > 0) {
            const float anim_ms = (float)eff_anim_ms;
            const float elapsed_ms = (float)elapsed_notif.count();
            const float steady_end = anim_ms + (float)noti_duration.count();
            float in_p = elapsed_ms / anim_ms;
            float out_p = (elapsed_ms - steady_end) / anim_ms;
            if (in_p > 1.0f) in_p = 1.0f;
            if (out_p < 0.0f) out_p = 0.0f;
            if (out_p > 1.0f) out_p = 1.0f;
            // smoothstep easing
            auto ease = [](float t) { return t * t * (3.0f - 2.0f * t); };
            popup_anim_alpha = ease(in_p) * (1.0f - ease(out_p));
            if (popup_cfg::get().animation == 2) { // zoom with slight overshoot
                if (in_p < 1.0f) {
                    float e = ease(in_p);
                    popup_zoom = (e < 0.7f)
                        ? 0.92f + 0.10f * (e / 0.7f)
                        : 1.02f - 0.02f * ((e - 0.7f) / 0.3f);
                } else {
                    popup_zoom = 1.0f - 0.04f * ease(out_p);
                }
            }
            settings_noti_alpha *= popup_anim_alpha;
        }

        ImGui::PushStyleColor(ImGuiCol_Border, is_rare_achievement
            ? ImVec4(32.0f / 255.0f, 24.0f / 255.0f, 8.0f / 255.0f, settings_noti_alpha)
            : ImVec4(0, 0, 0, settings_noti_alpha));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, is_achievement ? ImVec4(0,0,0,0) : get_notification_bg_rgba_safe());
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(255, 255, 255, settings_noti_alpha * 2));
        if (is_rare_achievement) {
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f);
        }

        // some extra window flags for each notification type
        ImGuiWindowFlags extra_flags = ImGuiWindowFlags_NoFocusOnAppearing;
        switch ((notification_type)it->type) {
            // games like "Mafia Definitive Edition" will pause the entire game/scene if focus was stolen
            // be less intrusive for notifications that do not require interaction
            case notification_type::achievement_progress:
            case notification_type::achievement:
            case notification_type::auto_accept_invite:
            case notification_type::message:
                extra_flags |= ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoInputs;
            break;

            case notification_type::invite:
            case notification_type::screenshot:
                // nothing (needs input for buttons)
            break;

            default:
                PRINT_DEBUG("error unhandled flags for type %i", (int)it->type);
            break;
        }

        std::string wnd_name = "NotiPopupShow" + std::to_string(it->id);

        // Keep achievement popups (incl. the settings preview) in front of
        // the Shift+Tab home UI. Only while the overlay is open, so focus
        // is never stolen from the game during normal play. The home UI
        // window itself uses NoBringToFrontOnFocus.
        // Focus only on the first frames so the popup comes to front once;
        // focusing every frame would steal input from the settings controls
        // while a preview is showing. The home UI window uses
        // NoBringToFrontOnFocus, so the popup stays in front afterwards.
        if (show_overlay && is_achievement && elapsed_notif.count() < 120) {
            ImGui::SetNextWindowFocus();
        }

        set_next_notification_pos({width, height}, elapsed_notif, noti_duration, *it, coords);
        if (is_achievement) {
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(0.0f, 0.0f));
            const float popup_w = 540.0f * (width / 1768.0f) * popup_cfg::get().scale;
            const float popup_h = 104.0f * (width / 1768.0f) * popup_cfg::get().scale;
            ImGui::SetNextWindowSizeConstraints(ImVec2(popup_w, popup_h), ImVec2(popup_w, popup_h));
        }
        if (ImGui::Begin(wnd_name.c_str(), nullptr,
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | extra_flags)) {
            switch ((notification_type)it->type) {
                case notification_type::achievement_progress:
                case notification_type::achievement: {
                    const auto &ach = it->ach.value();
                    if (true) {
                        // Achievement popup designs (540x104 design units, scaled).
                        // Phase 2: HUD circle / orbital ring / smartphone pop
                        // (light & dark) / PS4 style. Progress notifications keep
                        // the HUD design and slide animation.
                        const ImVec2 wp = ImGui::GetWindowPos();
                        const ImVec2 ws = ImGui::GetWindowSize();
                        const float sc = ws.x / 540.0f;
                        const float zoom = popup_zoom;
                        // design coords -> screen, zooming around the popup center
                        auto P = [&](float x, float y) {
                            return ImVec2(wp.x + (270.0f + (x - 270.0f) * zoom) * sc,
                                          wp.y + (52.0f + (y - 52.0f) * zoom) * sc);
                        };
                        ImDrawList* dl = ImGui::GetWindowDrawList();
                        const auto &pcfg2 = popup_cfg::get();
                        const int design = is_achievement ? pcfg2.design : 0;
                        const auto &fset = pcfg2.fonts[design];
                        // COL: always opaque (modulo fade animation).
                        // BG: background fill only, scaled by the opacity setting.
                        auto COL = [popup_anim_alpha](int r, int g, int b, int a) {
                            return IM_COL32(r, g, b, (int)(a * popup_anim_alpha));
                        };
                        auto BG = [popup_anim_alpha, &pcfg2](int r, int g, int b, int a) {
                            return IM_COL32(r, g, b, (int)(a * popup_anim_alpha * pcfg2.opacity));
                        };
                        // orbital hue-shifted variants of COL/BG (Phase 2.5)
                        const float hue_delta = pcfg2.orbital_hue - popup_cfg::orbital_default_hue;
                        auto HCOL = [popup_anim_alpha, hue_delta](int r, int g, int b, int a) {
                            int hr, hg, hb;
                            popup_cfg::hue_shift(r, g, b, hue_delta, hr, hg, hb);
                            return IM_COL32(hr, hg, hb, (int)(a * popup_anim_alpha));
                        };
                        auto HBG = [popup_anim_alpha, &pcfg2, hue_delta](int r, int g, int b, int a) {
                            int hr, hg, hb;
                            popup_cfg::hue_shift(r, g, b, hue_delta, hr, hg, hb);
                            return IM_COL32(hr, hg, hb, (int)(a * popup_anim_alpha * pcfg2.opacity));
                        };

                        // grade colors from shared trophy_metadata/<appid>.json,
                        // falling back to game-side trophy_grades.json
                        ImU32 cup = COL(205,130,80,255);
                        ImU32 cup_dark = COL(180,110,65,255);
                        int ach_grade_val = 0; // bronze unless metadata says otherwise
                        {
                            const auto &meta_map = popup_cfg::trophy_metadata(
                                settings->get_local_game_id().AppID());
                            auto mit = meta_map.find(ach.name);
                            if (mit != meta_map.end() && mit->second.grade >= 0) {
                                ach_grade_val = mit->second.grade;
                                if (mit->second.grade == 1) { cup = COL(205,215,228,255); cup_dark = COL(160,175,195,255); }
                                else if (mit->second.grade == 2) { cup = COL(232,199,106,255); cup_dark = COL(190,150,60,255); }
                                else if (mit->second.grade == 3) { cup = COL(170,220,255,255); cup_dark = COL(120,180,230,255); }
                            }
                        }
                        if (cup == COL(205,130,80,255)) {
                            static std::string grades_cache;
                            static bool grades_loaded = false;
                            if (!grades_loaded) {
                                grades_loaded = true;
                                std::ifstream gf(Local_Storage::get_game_settings_path() + "trophy_grades.json");
                                if (gf) grades_cache.assign(std::istreambuf_iterator<char>(gf), std::istreambuf_iterator<char>());
                            }
                            auto pos = grades_cache.find(ach.name);
                            if (pos != std::string::npos) {
                                auto gpos = grades_cache.find("\"grade\"", pos);
                                if (gpos != std::string::npos) {
                                    auto sub = grades_cache.substr(gpos, 40);
                                if (sub.find("silver") != std::string::npos) { cup = COL(205,215,228,255); cup_dark = COL(160,175,195,255); ach_grade_val = 1; }
                                    else if (sub.find("gold") != std::string::npos) { cup = COL(232,199,106,255); cup_dark = COL(190,150,60,255); ach_grade_val = 2; }
                                    else if (sub.find("platinum") != std::string::npos) { cup = COL(170,220,255,255); cup_dark = COL(120,180,230,255); ach_grade_val = 3; }
                                }
                            }
                        }

                        // provisional trophy cup drawing, centered at (cx, cy)
                        auto draw_cup = [&](float cx, float cy, float s, ImU32 col, ImU32 col_dark) {
                            auto Q = [&](float x, float y) { return P(cx + x * s, cy + y * s); };
                            dl->AddQuadFilled(Q(-16,-24), Q(16,-24), Q(11,2), Q(-11,2), col);
                            dl->PathArcTo(Q(-17,-13), 9*sc*zoom*s, 1.57f, 4.71f, 24); dl->PathStroke(col, 0, 3.0f*sc*zoom*s);
                            dl->PathArcTo(Q(17,-13), 9*sc*zoom*s, -1.57f, 1.57f, 24); dl->PathStroke(col, 0, 3.0f*sc*zoom*s);
                            dl->AddRectFilled(Q(-3,2), Q(3,14), col);
                            dl->AddRectFilled(Q(-13,14), Q(13,19), col_dark);
                        };
                        // rank icon image at the cup spot (492,52), drawn-cup fallback
                        auto draw_rank = [&]() {
                            bool platinum_tint = false;
                            unsigned long long tex = popup_cfg::trophy_icon_texture(
                                _renderer, pcfg2.trophy_icon_set, ach_grade_val, &platinum_tint);
                            if (tex) {
                                const ImU32 tint = platinum_tint
                                    ? COL(190,225,255,255) : COL(255,255,255,255);
                                dl->AddImage(tex, P(492 - 36, 52 - 36), P(492 + 36, 52 + 36),
                                             ImVec2(0,0), ImVec2(1,1), tint);
                            } else {
                                draw_cup(492, 52, 1.0f, cup, cup_dark);
                            }
                        };
                        auto draw_icon = [&](float x0, float y0, float x1, float y1, float rounding) {
                            if (ach.icon && ach.icon->GetResourceId() != 0) {
                                dl->AddImageRounded(ach.icon->GetResourceId(), P(x0,y0), P(x1,y1),
                                    ImVec2(0,0), ImVec2(1,1), COL(255,255,255,255), rounding*sc*zoom);
                            }
                        };
                        // title (first line) + description, per-design font
                        // sizes/offsets (Phase 2.5). Base font sizes are
                        // title=30 bold / desc=20 regular.
                        auto draw_texts = [&](float tx, float clip_r, ImU32 title_col, ImU32 desc_col, bool shadow) {
                            ImGui::PushFont(font_ach_title);
                            const float top_px = ImGui::GetFontSize() * pcfg2.scale * zoom * (fset.top_size / 30.0f);
                            dl->PushClipRect(P(tx, 2 + fset.top_offset), P(clip_r, 54 + fset.top_offset), true);
                            if (shadow) dl->AddText(font_ach_title, top_px, P(tx + 1, 15 + fset.top_offset), COL(0,0,0,160), ach.title.c_str());
                            dl->AddText(font_ach_title, top_px, P(tx, 14 + fset.top_offset), title_col, ach.title.c_str());
                            dl->PopClipRect();
                            ImGui::PopFont();
                            if (ach.description.size()) {
                                ImGui::PushFont(font_ach_desc);
                                const float bot_px = ImGui::GetFontSize() * pcfg2.scale * zoom * (fset.bottom_size / 20.0f);
                                dl->PushClipRect(P(tx, 50 + fset.bottom_offset), P(clip_r, 96 + fset.bottom_offset), true);
                                if (shadow) dl->AddText(font_ach_desc, bot_px, P(tx + 1, 57 + fset.bottom_offset), COL(0,0,0,140), ach.description.c_str());
                                dl->AddText(font_ach_desc, bot_px, P(tx, 56 + fset.bottom_offset), desc_col, ach.description.c_str());
                                dl->PopClipRect();
                                ImGui::PopFont();
                            }
                        };
                        // rotated ellipse arc as a polyline (orbital rings / trails)
                        auto ellipse_arc = [&](float cx, float cy, float rx, float ry, float rot_deg,
                                               float a0_deg, float a1_deg, ImU32 col, float thickness, bool closed) {
                            const float rot = rot_deg * 3.14159265f / 180.0f;
                            const int n = 72;
                            for (int i = 0; i <= n; ++i) {
                                float a = (a0_deg + (a1_deg - a0_deg) * i / n) * 3.14159265f / 180.0f;
                                float ex = rx * cosf(a), ey = ry * sinf(a);
                                dl->PathLineTo(P(cx + ex * cosf(rot) - ey * sinf(rot),
                                                 cy + ex * sinf(rot) + ey * cosf(rot)));
                            }
                            dl->PathStroke(col, closed ? ImDrawFlags_Closed : 0, thickness * sc * zoom);
                        };

                        if (design == 1) {
                            // --- Orbital ring ---
                            dl->AddRectFilled(P(2,2), P(538,102), HBG(13,24,58,205), 50*sc*zoom);
                            dl->AddRect(P(2,2), P(538,102), HCOL(120,170,255,190), 50*sc*zoom, 0, 1.0f);
                            // glowing rings around the icon (thick faint + thin bright)
                            ellipse_arc(60, 52, 54, 32, -24, 0, 360, HCOL(150,190,255,70), 3.5f, true);
                            ellipse_arc(60, 52, 54, 32, -24, 0, 360, HCOL(150,190,255,220), 1.2f, true);
                            ellipse_arc(60, 52, 52, 44, 18, 20, 330, COL(216,180,90,190), 1.0f, false);
                            ellipse_arc(60, 52, 50, 50, 0, 40, 320, HCOL(110,150,255,150), 1.0f, false);
                            // light trails, lower right
                            ellipse_arc(470, 150, 150, 80, 0, 200, 258, COL(216,180,90,170), 1.6f, false);
                            ellipse_arc(480, 160, 160, 85, 0, 202, 255, HCOL(120,180,255,130), 1.0f, false);
                            // sparkles
                            const float sparkles[][2] = {{150,16},{330,12},{505,24},{470,84},{210,90}};
                            for (auto &sp : sparkles) {
                                dl->AddCircleFilled(P(sp[0], sp[1]), 2.0f*sc*zoom, COL(255,240,200,230));
                            }
                            dl->AddLine(P(118,26), P(118,78), HCOL(220,232,255,200), 1.0f);
                            draw_icon(26, 20, 90, 84, 8);
                            draw_rank();
                            draw_texts(136, 466, COL(255,255,255,255), COL(230,238,248,255), true);
                        } else if (design == 2 || design == 3) {
                            // --- Smartphone pop (light / dark) ---
                            const bool dark = (design == 3);
                            // soft drop shadow (layered, counts as background)
                            for (int i = 4; i >= 1; --i) {
                                dl->AddRectFilled(P(6, 4 + i * 1.5f), P(534, 98 + i * 1.5f),
                                                  BG(0,0,0,26), 22*sc*zoom);
                            }
                            dl->AddRectFilled(P(4,2), P(536,98),
                                              dark ? BG(32,34,40,255) : BG(248,249,251,255), 22*sc*zoom);
                            // blue accent pill inside the left edge
                            dl->AddRectFilled(P(14,18), P(20,86), COL(0,140,255,255), 3*sc*zoom);
                            draw_icon(26, 20, 90, 84, 16);
                            dl->AddRect(P(26,20), P(90,84),
                                        dark ? COL(255,255,255,40) : COL(0,0,0,28), 16*sc*zoom, 0, 1.0f);
                            draw_rank();
                            draw_texts(108, 466,
                                       dark ? COL(255,255,255,255) : COL(24,26,32,255),
                                       dark ? COL(180,186,198,255) : COL(110,116,128,255),
                                       false);
                        } else if (design == 4) {
                            // --- PS4 style (plan B): sharp white card, trophy
                            // name on top (regular, size difference only),
                            // fixed text below ---
                            dl->AddRectFilled(P(2,2), P(538,102), BG(245,245,245,255));
                            dl->AddRect(P(2,2), P(538,102), COL(200,200,200,255), 0.0f, 0, 1.0f);
                            draw_icon(24, 20, 88, 84, 0);
                            dl->AddRect(P(24,20), P(88,84), COL(180,180,180,255), 0.0f, 0, 1.0f);
                            ImGui::PushFont(font_ach_desc);
                            // first line: trophy name, regular weight
                            dl->PushClipRect(P(108, 5 + fset.top_offset), P(450, 52 + fset.top_offset), true);
                            dl->AddText(font_ach_desc,
                                        ImGui::GetFontSize() * pcfg2.scale * zoom * (fset.top_size / 20.0f),
                                        P(108, 11 + fset.top_offset), COL(40,40,40,255),
                                        ach.title.c_str());
                            dl->PopClipRect();
                            // second line: fixed text
                            dl->PushClipRect(P(108, 50 + fset.bottom_offset), P(450, 96 + fset.bottom_offset), true);
                            dl->AddText(font_ach_desc,
                                        ImGui::GetFontSize() * pcfg2.scale * zoom * (fset.bottom_size / 20.0f),
                                        P(108, 58 + fset.bottom_offset), COL(60,60,60,255),
                                        "トロフィーを獲得しました！");
                            dl->PopClipRect();
                            ImGui::PopFont();
                            // right badge: black circle, blue glowing ring, white cup
                            dl->AddCircleFilled(P(492,52), 40*sc*zoom, COL(80,160,255,55));
                            dl->AddCircleFilled(P(492,52), 37*sc*zoom, COL(80,160,255,85));
                            dl->AddCircleFilled(P(492,52), 34*sc*zoom, COL(10,10,12,255));
                            dl->AddCircle(P(492,52), 34*sc*zoom, COL(110,190,255,255), 0, 2.5f*sc*zoom);
                            draw_cup(492, 52, 0.8f, COL(245,245,245,255), COL(190,190,195,255));
                        } else {
                            // --- HUD circle minimal (existing design) ---
                            dl->AddRectFilled(P(8,8), P(535,96), BG(8,14,26,165));
                            const ImU32 pale = COL(235,242,250,235);
                            const ImU32 silver = COL(190,205,225,220);
                            const ImU32 dim = COL(150,170,195,130);
                            const ImU32 gold = COL(216,180,90,220);
                            dl->AddLine(P(88,14), P(512,14), pale, 1.0f);
                            dl->AddLine(P(88,90), P(512,90), pale, 1.0f);
                            dl->AddLine(P(512,14), P(512,22), pale, 1.0f);
                            dl->AddLine(P(512,82), P(512,90), pale, 1.0f);
                            dl->AddRectFilled(P(520,18), P(524,22), BG(215,228,242,160));
                            dl->AddRectFilled(P(530,28), P(533,31), BG(215,228,242,110));
                            dl->AddRectFilled(P(522,80), P(525,83), BG(215,228,242,120));
                            const ImVec2 cc = P(58,52);
                            dl->PathArcTo(cc, 48*sc*zoom, -0.87f, 4.19f, 48); dl->PathStroke(pale, 0, 1.0f);
                            dl->PathArcTo(cc, 42*sc*zoom, 1.92f, 5.93f, 48); dl->PathStroke(silver, 0, 1.0f);
                            dl->PathArcTo(cc, 36*sc*zoom, 0.0f, 6.283f, 48); dl->PathStroke(dim, 0, 1.0f);
                            dl->PathArcTo(cc, 45*sc*zoom, -1.22f, 0.52f, 32); dl->PathStroke(gold, 0, 1.0f);
                            for (int i=0;i<8;i++){ float a=i*0.785f;
                                dl->AddLine(ImVec2(cc.x+46*sc*zoom*cosf(a), cc.y+46*sc*zoom*sinf(a)),
                                            ImVec2(cc.x+50*sc*zoom*cosf(a), cc.y+50*sc*zoom*sinf(a)), silver, 1.0f); }
                            dl->AddLine(P(118,26), P(118,78), COL(255,255,255,140), 1.0f);
                            draw_icon(26, 20, 90, 84, 8);
                            draw_rank();
                            draw_texts(136, 466, COL(255,255,255,255), COL(230,238,248,255), true);
                        }
                        ImGui::Dummy(ImVec2(1.0f, 1.0f));
                        break;
                    }
                    auto &icon_rsrc = (notification_type)it->type == notification_type::achievement
                        ? ach.icon
                        : ach.icon_gray;
                    if (icon_rsrc->GetResourceId() != 0 && ImGui::BeginTable("imgui_table", 2)) {
                        ImGui::TableSetupColumn("imgui_table_image", ImGuiTableColumnFlags_WidthFixed, settings->overlay_appearance.icon_size);
                        ImGui::TableSetupColumn("imgui_table_text");
                        ImGui::TableNextRow(ImGuiTableRowFlags_None, settings->overlay_appearance.icon_size);

                        ImGui::TableSetColumnIndex(0);
                        ImGui::Image(icon_rsrc->GetResourceId(), ImVec2(settings->overlay_appearance.icon_size, settings->overlay_appearance.icon_size));
                        ImGui::TableSetColumnIndex(1);
                        ImGui::PushFont(font_ach_title);
                        ImGui::TextWrapped("%s", ach.title.c_str());
                        ImGui::PopFont();
                        if (ach.description.size()) {
                            ImGui::PushFont(font_ach_desc);
                            ImGui::TextWrapped("%s", ach.description.c_str());
                            ImGui::PopFont();
                        }

                        ImGui::EndTable();
                    } else {
                        ImGui::PushFont(font_ach_title);
                        ImGui::TextWrapped("%s", ach.title.c_str());
                        ImGui::PopFont();
                        if (ach.description.size()) {
                            ImGui::PushFont(font_ach_desc);
                            ImGui::TextWrapped("%s", ach.description.c_str());
                            ImGui::PopFont();
                        }
                    }

                    if ((notification_type)it->type == notification_type::achievement_progress) {
                        add_ach_progressbar(ach);
                    }
                }
                break;

                case notification_type::invite: {
                    ImGui::TextWrapped("%s", it->message.c_str());
                    if (ImGui::Button(translationJoin[current_language])) {
                        it->frd->second.window_state |= window_state_join;
                        friend_actions_temp.push(it->frd->first);
                        // when we click "accept game invite" from someone else, we want to remove this notification immediately since it's no longer relevant
                        // this assignment will make the notification elapsed time insanely large
                        it->start_time = {};
                    }
                }
                break;

                case notification_type::message:
                    ImGui::TextWrapped("%s", it->message.c_str());
                break;

                case notification_type::auto_accept_invite:
                case notification_type::screenshot:
                    ImGui::TextWrapped("%s", it->message.c_str());
                break;

                default:
                    PRINT_DEBUG("error unhandled notification for type %i", (int)it->type);
                break;
            }

            if (false && is_achievement) {
                const ImVec2 wnd_pos = ImGui::GetWindowPos();
                const ImVec2 wnd_size = ImGui::GetWindowSize();
                if (is_rare_achievement) {
                    // Glowing gold border for the notification window (same effect as the
                    // achievement list icon): 3 semi-transparent outer rings + a solid
                    // bright inner line.  Outer rings go in the background draw list so
                    // they can extend past the window bounds.
                    const float inset = 2.0f;
                    const ImVec2 border_min(wnd_pos.x + inset, wnd_pos.y + inset);
                    const ImVec2 border_max(wnd_pos.x + wnd_size.x - inset, wnd_pos.y + wnd_size.y - inset);
                    const float rounding = settings->overlay_appearance.notification_rounding;
                    const int   steps = 4;
                    const float step_px = 1.8f;
                    const float max_expand = step_px * (float)steps;

                    // Use the foreground draw list with a clip rect that extends past
                    // the window bounds, otherwise the window background clips the rings.
                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    dl->PushClipRect(
                        ImVec2(wnd_pos.x - max_expand, wnd_pos.y - max_expand),
                        ImVec2(wnd_pos.x + wnd_size.x + max_expand,
                               wnd_pos.y + wnd_size.y + max_expand),
                        false);
                    for (int i = steps; i >= 1; --i) {
                        const float expand = step_px * (float)i;
                        const ImVec2 lo(border_min.x - expand, border_min.y - expand);
                        const ImVec2 hi(border_max.x + expand, border_max.y + expand);
                        const int a = (int)(180.0f * (1.0f - (float)(i - 1) / (float)steps) * settings_noti_alpha);
                        dl->AddRect(lo, hi, IM_COL32(218, 165, 32, a), rounding + expand, 0, 2.0f);
                    }
                    dl->PopClipRect();

                    ImGui::GetWindowDrawList()->AddRect(
                        border_min,
                        border_max,
                        IM_COL32(255, 215, 90, (int)(220.0f * settings_noti_alpha)),
                        rounding,
                        0,
                        2.0f);
                } else {
                    const float inset = 1.0f;
                    const ImVec2 inner_min(wnd_pos.x + inset, wnd_pos.y + inset);
                    const ImVec2 inner_max(wnd_pos.x + wnd_size.x - inset, wnd_pos.y + wnd_size.y - inset);
                    const ImU32 accent_color = ImGui::ColorConvertFloat4ToU32(
                        ImVec4(1.0f, 1.0f, 1.0f, 0.82f * settings_noti_alpha));

                    ImGui::GetWindowDrawList()->AddRect(
                        inner_min,
                        inner_max,
                        accent_color,
                        settings->overlay_appearance.notification_rounding,
                        0,
                        2.0f);
                }
            }

            if (is_rare_achievement) {
                const float shimmer_duration_ms = 700.0f;
                const float shimmer_delay_ms = 450.0f;
                const float shimmer_elapsed_ms = static_cast<float>(
                    elapsed_notif.count() - settings->overlay_appearance.notification_animation) - shimmer_delay_ms;
                if (shimmer_elapsed_ms >= 0.0f && shimmer_elapsed_ms <= shimmer_duration_ms) {
                    float shimmer_t = shimmer_elapsed_ms / shimmer_duration_ms;
                    if (shimmer_t < 0.0f) shimmer_t = 0.0f;
                    if (shimmer_t > 1.0f) shimmer_t = 1.0f;

                    const ImVec2 wnd_pos = ImGui::GetWindowPos();
                    const ImVec2 wnd_size = ImGui::GetWindowSize();
                    const ImVec2 wnd_max(wnd_pos.x + wnd_size.x, wnd_pos.y + wnd_size.y);
                    const float sweep_width = wnd_size.x * 0.18f;
                    const float sweep_x = wnd_pos.x - sweep_width + (wnd_size.x + sweep_width * 2.0f) * shimmer_t;
                    const float alpha = (1.0f - shimmer_t) * 0.22f * settings_noti_alpha;

                    ImDrawList* draw_list = ImGui::GetWindowDrawList();
                    draw_list->PushClipRect(wnd_pos, wnd_max, true);
                    draw_list->AddQuadFilled(
                        ImVec2(sweep_x - sweep_width, wnd_pos.y),
                        ImVec2(sweep_x, wnd_pos.y),
                        ImVec2(sweep_x + sweep_width, wnd_max.y),
                        ImVec2(sweep_x, wnd_max.y),
                        ImGui::ColorConvertFloat4ToU32(ImVec4(1.0f, 0.88f, 0.45f, alpha)));
                    draw_list->PopClipRect();
                }
            }

        }

        ImGui::End();
        if (is_achievement) {
            ImGui::PopStyleVar(2);
        }

        if (is_rare_achievement) {
            ImGui::PopStyleVar();
        }
        ImGui::PopStyleColor(3);
    }

    ImGui::PopStyleVar();
    ImGui::PopFont();

    // erase all notifications whose visible time exceeded the max
    notifications.erase(std::remove_if(notifications.begin(), notifications.end(), [this](const Notification &item) {
        if (item.expired) {
            PRINT_DEBUG("removing a notification");
            allow_renderer_frame_processing(false);
            // uncomment this block to restore app input focus
            switch ((notification_type)item.type) {
                // we want to restore focus for these ones
                case notification_type::invite:
                    obscure_game_input(false);
                break;

                // not effective
                case notification_type::achievement_progress:
                case notification_type::achievement:
                case notification_type::auto_accept_invite:
                case notification_type::message:
                case notification_type::screenshot:
                    // nothing
                break;

                default:
                    PRINT_DEBUG("error unhandled remove for type %i", (int)item.type);
                break;
            }

            // Archive to notification history (lightweight copy, no pointers/GPU resources)
            {
                NotificationHistoryEntry entry{};
                // Use actual achievement unlock time when available,
                // otherwise fall back to the notification display time.
                if (item.ach.has_value() && item.ach->unlock_time > 0) {
                    entry.timestamp = std::chrono::milliseconds(
                        static_cast<long long>(item.ach->unlock_time) * 1000);
                } else {
                    entry.timestamp = item.start_time;
                }
                entry.type = item.type;
                entry.message = item.message;
                if (notification_history.size() >= MAX_NOTIFICATION_HISTORY) {
                    notification_history.pop_front();
                }
                notification_history.push_back(std::move(entry));
                notification_history_cache_dirty = true;
            }

            return true;
        }

        return false;
    }), notifications.end());

    if (!friend_actions_temp.empty()) {
        while (!friend_actions_temp.empty()) {
            has_friend_action.push(friend_actions_temp.front());
            friend_actions_temp.pop();
        }
    }
}

void Steam_Overlay::add_auto_accept_invite_notification()
{
    PRINT_DEBUG_ENTRY();
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);
    if (!Ready()) return;

    char tmp[TRANSLATION_BUFFER_SIZE]{};
    snprintf(tmp, sizeof(tmp), "%s", translationAutoAcceptFriendInvite[current_language]);

    submit_notification(notification_type::auto_accept_invite, tmp);
    notify_sound_auto_accept_friend_invite();
}

void Steam_Overlay::add_invite_notification(std::pair<const Friend, friend_window_state>& wnd_state)
{
    if (settings->disable_overlay_friend_notification) return;

    PRINT_DEBUG_ENTRY();
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);
    if (!Ready()) return;

    char tmp[TRANSLATION_BUFFER_SIZE]{};
    auto &first_friend = wnd_state.first;
    auto &name = first_friend.name();
    snprintf(tmp, sizeof(tmp), translationInvitedYouToJoinTheGame[current_language], name.c_str(), (uint64)first_friend.appid());

    submit_notification(notification_type::invite, tmp, &wnd_state);
}

void Steam_Overlay::post_achievement_notification(Overlay_Achievement &ach, bool for_progress)
{
    if (settings->disable_overlay_achievement_notification) return;

    PRINT_DEBUG_ENTRY();
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);
    if (!Ready()) return;
// Get current time
    auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch());

    // Calculate scheduled show time based on rate limiting
    std::chrono::milliseconds scheduled_show_time;
    int delay_ms = settings->achievement_notification_delay_ms;

    PRINT_DEBUG("Achievement delay: %d ms", delay_ms);

    if (delay_ms <= 0) {
        // No delay - show immediately
        scheduled_show_time = now;
    } else {
        // Apply rate limiting: earliest show time is last_scheduled_show_time + delay
        scheduled_show_time = std::max(now, last_scheduled_show_time + std::chrono::milliseconds(delay_ms));
    }

    // Create scheduled achievement entry
    ScheduledAchievement scheduled_ach;
    scheduled_ach.ach = ach;
    scheduled_ach.for_progress = for_progress;
    scheduled_ach.trigger_time = now;
    scheduled_ach.scheduled_show_time = scheduled_show_time;

    // Add to queue
    achievement_queue.push_back(scheduled_ach);

    // Update last scheduled show time for next item
    last_scheduled_show_time = scheduled_show_time;

    PRINT_DEBUG("Achievement queued: '%s', scheduled for %lld ms, delay=%d ms", 
                ach.name.c_str(), (long long)scheduled_show_time.count(), delay_ms);
}

void Steam_Overlay::process_achievement_queue()
{
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);
    if (!Ready()) return;
    if (achievement_queue.empty()) return;

    // Get current time
    auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch());

    // Process all ready achievements
    while (!achievement_queue.empty()) {
        auto& scheduled_ach = achievement_queue.front();

        // Check if it's time to show this notification
        PRINT_DEBUG("Queue check: scheduled=%lld, now=%lld, diff=%lld",
                    (long long)scheduled_ach.scheduled_show_time.count(),
                    (long long)now.count(),
                    (long long)(now - scheduled_ach.scheduled_show_time).count());
        if (scheduled_ach.scheduled_show_time <= now) {
            // Show the notification
            bool achieved = !scheduled_ach.for_progress;
            // force upload to GPU if the pagination is request-based
            try_load_ach_icon(scheduled_ach.ach, achieved, settings->paginated_achievements_icons == 0);

            submit_notification(
                scheduled_ach.for_progress ? notification_type::achievement_progress : notification_type::achievement,
                scheduled_ach.ach.title + "\n" + scheduled_ach.ach.description,
                {},
                &scheduled_ach.ach
            );

            // Play sound when notification is actually shown (delayed with queue)
            notify_sound_user_achievement();

            PRINT_DEBUG("Achievement shown: '%s' at %lld ms", 
                        scheduled_ach.ach.name.c_str(), (long long)now.count());

            // Remove from queue
            achievement_queue.pop_front();
        } else {
            // This achievement is not ready yet, and queue is ordered by scheduled time,
            // so no more achievements will be ready either
            break;
        }
    }

}

bool Steam_Overlay::try_load_ach_icon(Overlay_Achievement &ach, bool achieved, bool upload_new_icon_to_gpu)
{
    if (!_renderer) return false;
    if (settings->paginated_achievements_icons < 0) return false; // no icons are loaded anyway
    if (!settings->overlay_upload_achs_icons_to_gpu) return false; // don't upload anything to the GPU

    auto &icon_rsrc = achieved ? ach.icon : ach.icon_gray;
    if (icon_rsrc->GetResourceId() != 0) return true;

    // icons needs to be loaded, but we're not allowed
    if (!upload_new_icon_to_gpu) return false;

    int &icon_handle = achieved ? ach.icon_handle : ach.icon_gray_handle;
    if (Settings::UNLOADED_IMAGE_HANDLE == icon_handle) { // not loaded yet
        icon_handle = get_steam_client()->steam_user_stats->get_achievement_icon_handle(ach.name, achieved);
    }
    auto image_info = settings->get_image(icon_handle);
    if (image_info) {
        int icon_size = static_cast<int>(settings->overlay_appearance.icon_size);
        //icon_rsrc->SetAutoLoad(InGameOverlay::ResourceAutoLoad_t::OnUse);
        icon_rsrc->AttachResource((void*)image_info->data.c_str(), icon_size, icon_size);

        PRINT_DEBUG("'%s' (result=%i)", ach.name.c_str(), (int)icon_rsrc->GetResourceId() != 0);
    }

    return icon_rsrc->GetResourceId() != 0;
}

// Try to make this function as short as possible or it might affect game's fps.
void Steam_Overlay::overlay_render_proc()
{
    std::lock_guard lock(overlay_mutex);

    if (!Ready()) return;

    // Process achievement queue to show scheduled notifications
    process_achievement_queue();

    // -- Screenshot hotkey detection --
    if (_renderer && settings->enable_screenshot && !screenshot_keys.empty()) {
#ifdef __WINDOWS__
        // Only respond when the game window is focused
        bool screenshot_focused = true;
        {
            HWND fg = GetForegroundWindow();
            if (fg) {
                DWORD fg_pid = 0;
                GetWindowThreadProcessId(fg, &fg_pid);
                if (fg_pid != GetCurrentProcessId())
                    screenshot_focused = false;
            }
        }

        if (screenshot_focused) {
            // Map ToggleKey to Windows VK codes and check state
            auto toggleKeyToVK = [](InGameOverlay::ToggleKey key) -> int {
                switch (key) {
                    case InGameOverlay::ToggleKey::SHIFT: return VK_SHIFT;
                    case InGameOverlay::ToggleKey::CTRL:  return VK_CONTROL;
                    case InGameOverlay::ToggleKey::ALT:   return VK_MENU;
                    case InGameOverlay::ToggleKey::TAB:   return VK_TAB;
                    case InGameOverlay::ToggleKey::F1:    return VK_F1;
                    case InGameOverlay::ToggleKey::F2:    return VK_F2;
                    case InGameOverlay::ToggleKey::F3:    return VK_F3;
                    case InGameOverlay::ToggleKey::F4:    return VK_F4;
                    case InGameOverlay::ToggleKey::F5:    return VK_F5;
                    case InGameOverlay::ToggleKey::F6:    return VK_F6;
                    case InGameOverlay::ToggleKey::F7:    return VK_F7;
                    case InGameOverlay::ToggleKey::F8:    return VK_F8;
                    case InGameOverlay::ToggleKey::F9:    return VK_F9;
                    case InGameOverlay::ToggleKey::F10:   return VK_F10;
                    case InGameOverlay::ToggleKey::F11:   return VK_F11;
                    case InGameOverlay::ToggleKey::F12:   return VK_F12;
                    default: return 0;
                }
            };

            bool all_pressed = true;
            for (auto k : screenshot_keys) {
                int vk = toggleKeyToVK(k);
                if (!vk || !(GetAsyncKeyState(vk) & 0x8000)) {
                    all_pressed = false;
                    break;
                }
            }

            // Rising edge detection + cooldown (1 second).
            // `prev_initialized` ensures we don't fire a false trigger on the first call when the
            // user happens to be holding the hotkey when the overlay is first loaded.
            static bool prev_screenshot_keys = false;
            static bool prev_initialized = false;
            static std::chrono::steady_clock::time_point last_screenshot_time_local{};
            auto now_local = std::chrono::steady_clock::now();
            bool rising_edge = false;
            if (prev_initialized) {
                rising_edge = all_pressed && !prev_screenshot_keys;
            }
            prev_screenshot_keys = all_pressed;
            prev_initialized = true;

            if (rising_edge && (now_local - last_screenshot_time_local) > std::chrono::seconds(1)) {
                last_screenshot_time_local = now_local;
                PRINT_DEBUG("Screenshot hotkey triggered");
                _renderer->TakeScreenshot(InGameOverlay::ScreenshotType_t::BeforeOverlay);
            }
        }
#else
        // Non-Windows: use ToggleKey to ImGui mapping
        auto toggleKeyToImGui = [](InGameOverlay::ToggleKey key) -> ImGuiKey {
            switch (key) {
                case InGameOverlay::ToggleKey::SHIFT: return ImGuiKey_LeftShift;
                case InGameOverlay::ToggleKey::CTRL:  return ImGuiKey_LeftCtrl;
                case InGameOverlay::ToggleKey::ALT:   return ImGuiKey_LeftAlt;
                case InGameOverlay::ToggleKey::TAB:   return ImGuiKey_Tab;
                case InGameOverlay::ToggleKey::F1:    return ImGuiKey_F1;
                case InGameOverlay::ToggleKey::F2:    return ImGuiKey_F2;
                case InGameOverlay::ToggleKey::F3:    return ImGuiKey_F3;
                case InGameOverlay::ToggleKey::F4:    return ImGuiKey_F4;
                case InGameOverlay::ToggleKey::F5:    return ImGuiKey_F5;
                case InGameOverlay::ToggleKey::F6:    return ImGuiKey_F6;
                case InGameOverlay::ToggleKey::F7:    return ImGuiKey_F7;
                case InGameOverlay::ToggleKey::F8:    return ImGuiKey_F8;
                case InGameOverlay::ToggleKey::F9:    return ImGuiKey_F9;
                case InGameOverlay::ToggleKey::F10:   return ImGuiKey_F10;
                case InGameOverlay::ToggleKey::F11:   return ImGuiKey_F11;
                case InGameOverlay::ToggleKey::F12:   return ImGuiKey_F12;
                default: return ImGuiKey_None;
            }
        };

        bool all_pressed = true;
        for (auto k : screenshot_keys) {
            ImGuiKey ik = toggleKeyToImGui(k);
            if (ik == ImGuiKey_None || !ImGui::IsKeyDown(ik)) {
                all_pressed = false;
                break;
            }
        }

        // Rising edge detection + cooldown (1 second). Skip the first frame so we don't
        // trigger a false-positive if the user is already holding the hotkey.
        static bool prev_screenshot_keys = false;
        static bool prev_initialized = false;
        static std::chrono::steady_clock::time_point last_screenshot_time_local{};
        auto now_local = std::chrono::steady_clock::now();
        bool rising_edge = false;
        if (prev_initialized) {
            rising_edge = all_pressed && !prev_screenshot_keys;
        }
        prev_screenshot_keys = all_pressed;
        prev_initialized = true;

        if (rising_edge && (now_local - last_screenshot_time_local) > std::chrono::seconds(1)) {
            last_screenshot_time_local = now_local;
            PRINT_DEBUG("Screenshot hotkey triggered");
            _renderer->TakeScreenshot(InGameOverlay::ScreenshotType_t::BeforeOverlay);
        }
#endif
    }

    // Process any captured screenshots and save them to disk
    process_captured_screenshots();

    if (show_overlay) {
        render_main_window();
        render_gallery_window();
    }

    // Pinned screenshot (always rendered when active, click-through when overlay closed)
    render_pinned_screenshot();

    if (notifications.size()) {
        ImGuiIO &io = ImGui::GetIO();
        build_notifications(io.DisplaySize.x, io.DisplaySize.y);
    }

    if (stats.show_any_stats()) {
        stats.render_stats(current_language);
    }

    load_next_ach_icon();
}

uint32 Steam_Overlay::apply_global_style_color()
{
    uint32 style_color_stack = 0;
    if ((settings->overlay_appearance.background_r >= 0) &&
        (settings->overlay_appearance.background_g >= 0) &&
        (settings->overlay_appearance.background_b >= 0) &&
        (settings->overlay_appearance.background_a >= 0)) {
        ImVec4 colorSet = ImVec4(
            settings->overlay_appearance.background_r,
            settings->overlay_appearance.background_g,
            settings->overlay_appearance.background_b,
            settings->overlay_appearance.background_a
        );
        ImGui::PushStyleColor(ImGuiCol_WindowBg, colorSet);
        style_color_stack += 1;
    }

    if ((settings->overlay_appearance.element_r >= 0) &&
        (settings->overlay_appearance.element_g >= 0) &&
        (settings->overlay_appearance.element_b >= 0) &&
        (settings->overlay_appearance.element_a >= 0)) {
        ImVec4 colorSet = ImVec4(
            settings->overlay_appearance.element_r,
            settings->overlay_appearance.element_g,
            settings->overlay_appearance.element_b,
            settings->overlay_appearance.element_a
        );
        ImGui::PushStyleColor(ImGuiCol_TitleBgActive, colorSet);
        ImGui::PushStyleColor(ImGuiCol_Button, colorSet);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, colorSet);
        ImGui::PushStyleColor(ImGuiCol_ResizeGrip, colorSet);
        style_color_stack += 4;
    }

    if ((settings->overlay_appearance.element_hovered_r >= 0) &&
        (settings->overlay_appearance.element_hovered_g >= 0) &&
        (settings->overlay_appearance.element_hovered_b >= 0) &&
        (settings->overlay_appearance.element_hovered_a >= 0)) {
        ImVec4 colorSet = ImVec4(
            settings->overlay_appearance.element_hovered_r,
            settings->overlay_appearance.element_hovered_g,
            settings->overlay_appearance.element_hovered_b,
            settings->overlay_appearance.element_hovered_a
        );
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, colorSet);
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, colorSet);
        ImGui::PushStyleColor(ImGuiCol_ResizeGripHovered, colorSet);
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, colorSet);
        style_color_stack += 4;
    }

    if ((settings->overlay_appearance.element_active_r >= 0) &&
        (settings->overlay_appearance.element_active_g >= 0) &&
        (settings->overlay_appearance.element_active_b >= 0) &&
        (settings->overlay_appearance.element_active_a >= 0)) {
        ImVec4 colorSet = ImVec4(
            settings->overlay_appearance.element_active_r,
            settings->overlay_appearance.element_active_g,
            settings->overlay_appearance.element_active_b,
            settings->overlay_appearance.element_active_a
        );
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, colorSet);
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, colorSet);
        ImGui::PushStyleColor(ImGuiCol_ResizeGripActive, colorSet);
        ImGui::PushStyleColor(ImGuiCol_Header, colorSet);
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, colorSet);
        style_color_stack += 5;
    }

    return style_color_stack;
}

// Try to make this function as short as possible or it might affect game's fps.

//
// Shift+Tab home UI (2026-12-25 redesign, replaces the old main window,
// achievement window, popup settings panel and font window):
//  - full-screen translucent layout, 1768x992 design coordinates scaled
//    to the display size; the game stays faintly visible behind it
//  - header: game title, date + time
//  - left: trophy aggregate card + progress card (wheel-scrollable)
//  - right: menu tiles + playtime + exit button; clicking a card/tile
//    switches the right pane to a detail screen with a short fade
//  - back: Esc key, mouse back button (XButton1), or the 戻る affordance
//  - legacy windows (user info, friends, notification history, global
//    settings, URL, warning) are still available from その他
// No per-frame disk access: achievement aggregate/progress are cached and
// recomputed at most once per second while the overlay is open.
void Steam_Overlay::render_main_window()
{
    ImGuiIO &io = ImGui::GetIO();
    const float W = io.DisplaySize.x;
    const float H = io.DisplaySize.y;
    if (W <= 0.0f || H <= 0.0f) return;
    const float sx = W / 1768.0f;
    const float sy = H / 992.0f;
    auto X = [&](float v) { return v * sx; };
    auto Y = [&](float v) { return v * sy; };

    popup_cfg::ensure_loaded(settings);
    popup_cfg::PopupSettings &pcfg = popup_cfg::get();

    enum class HomeScreen { Home, AchList, Progress, Popup, Rumble, Master, Other };
    struct HomeState {
        HomeScreen screen = HomeScreen::Home;
        long long fade_start_ms = 0;
        int popup_tab = 0; // 0=基本 1=フォント
        bool initialized = false;
        bool prev_esc = false;
        bool prev_x1 = false;
        bool blank_press_armed = false; // press started on empty area
        long long last_render_ms = 0;
        // achievement cache
        long long cache_ms = -100000;
        int total = 0;
        int unlocked = 0;
        int grade_total[4] = {0, 0, 0, 0};    // bronze, silver, gold, platinum
        int grade_unlocked[4] = {0, 0, 0, 0};
        std::vector<size_t> progress_idx{};
        std::vector<size_t> recent_idx{}; // most recent unlocked (<=6)
        bool has_progress_data = false;
        std::vector<size_t> ach_idx{};
        std::unordered_map<std::string, int> grades{};
        bool grades_loaded = false;
        std::unordered_set<std::string> revealed_hidden{}; // session only
        // rumble settings (loaded when the screen is opened)
        bool rumble_loaded = false;
        int rumble_multiplier = 100;
        int rumble_min_duration = 250;
        int rumble_haptic = 60;
        // clock cache (formatted once per second)
        long long clock_sec = -1;
        std::string clock_time{};
        std::string clock_date{};
        // game title cache
        bool title_loaded = false;
        std::string game_title{};
        bool show_friends_window = false;
    };
    static HomeState st;
    auto now_ms = []() {
        return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    if (!st.initialized) {
        st.initialized = true;
        st.last_render_ms = now_ms();
        if (show_achievements) st.screen = HomeScreen::AchList;
        show_achievements = false; // replaced by the home UI list
    }
    auto set_screen = [&](HomeScreen next) {
        if (st.screen != next) {
            st.screen = next;
            st.fade_start_ms = now_ms();
            if (next == HomeScreen::Rumble) st.rumble_loaded = false;
        }
    };

    // --- back navigation: Esc / mouse back button (XButton1) ---
    {
        bool esc_down = ImGui::IsKeyDown(ImGuiKey_Escape);
        bool x1_down = io.MouseDown[3]; // ImGuiMouseButton_COUNT == 5, index 3 = X1
#ifdef __WINDOWS__
        // The renderer backend may not feed X buttons / Esc to ImGui, so
        // also poll the OS while the overlay is open (input is obscured
        // from the game in this state).
        esc_down = esc_down || (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
        x1_down = x1_down || (GetAsyncKeyState(VK_XBUTTON1) & 0x8000) != 0;
#endif
        // Reopening the overlay: start from the home screen and ignore
        // keys/buttons that were already held down when it opened.
        // Driven by the actual closed->open transition (ShowOverlay),
        // not by a render time gap: frame hitches while open must not
        // reset the screen.
        const long long render_now = now_ms();
        st.last_render_ms = render_now;
        if (home_ui_reset_pending) {
            home_ui_reset_pending = false;
            st.screen = HomeScreen::Home;
            st.fade_start_ms = render_now;
            st.prev_esc = esc_down;
            st.prev_x1 = x1_down;
        }
        const bool esc_pressed = esc_down && !st.prev_esc;
        const bool x1_pressed = x1_down && !st.prev_x1;
        st.prev_esc = esc_down;
        st.prev_x1 = x1_down;
        if ((esc_pressed && !io.WantTextInput) || x1_pressed) {
            if (show_settings || show_user_info || show_notification_history ||
                st.show_friends_window || show_screenshots_window) {
                show_settings = false;
                show_user_info = false;
                show_notification_history = false;
                st.show_friends_window = false;
                show_screenshots_window = false;
            } else if (st.screen != HomeScreen::Home) {
                set_screen(HomeScreen::Home);
            } else {
                ShowOverlay(false);
                return;
            }
        }
    }

    // --- achievement aggregate / progress cache (<= 1 recompute/sec) ---
    {
        const long long now = now_ms();
        if (now - st.cache_ms >= 1000) {
            st.cache_ms = now;
            // refresh achieved/progress from memory (no disk access)
            if (auto *stats_api = get_steam_client()->steam_user_stats) {
                for (auto &ach : achievements) {
                    bool achieved = false;
                    uint32 unlock_time = 0;
                    if (stats_api->GetAchievementAndUnlockTime(ach.name.c_str(), &achieved, &unlock_time)) {
                        ach.achieved = achieved;
                        ach.unlock_time = unlock_time;
                    }
                    float pmin = 0, pmax = 0;
                    if (stats_api->GetAchievementProgressLimits(ach.name.c_str(), &pmin, &pmax)) {
                        ach.progress = (uint32)pmin;
                        ach.max_progress = (uint32)pmax;
                    }
                }
            }
            if (!st.grades_loaded) {
                st.grades_loaded = true;
                // shared trophy_metadata/<appid>.json first
                for (const auto &kv : popup_cfg::trophy_metadata(
                         settings->get_local_game_id().AppID())) {
                    if (kv.second.grade >= 0) st.grades[kv.first] = kv.second.grade;
                }
                // game-side trophy_grades.json as fallback
                std::ifstream gf(Local_Storage::get_game_settings_path() + "trophy_grades.json");
                if (gf) {
                    std::string text((std::istreambuf_iterator<char>(gf)), std::istreambuf_iterator<char>());
                    for (const auto &ach : achievements) {
                        if (ach.name.empty()) continue;
                        auto pos = text.find("\"" + ach.name + "\"");
                        if (pos == std::string::npos) continue;
                        auto gpos = text.find("\"grade\"", pos);
                        if (gpos == std::string::npos) continue;
                        std::string sub = text.substr(gpos, 40);
                        if (st.grades.count(ach.name)) continue;
                        if (sub.find("platinum") != std::string::npos) st.grades[ach.name] = 3;
                        else if (sub.find("gold") != std::string::npos) st.grades[ach.name] = 2;
                        else if (sub.find("silver") != std::string::npos) st.grades[ach.name] = 1;
                        else st.grades[ach.name] = 0;
                    }
                }
            }
            st.total = (int)achievements.size();
            st.unlocked = 0;
            for (int g = 0; g < 4; ++g) st.grade_total[g] = st.grade_unlocked[g] = 0;
            st.progress_idx.clear();
            st.has_progress_data = false;
            std::vector<size_t> unlocked_idx, locked_idx;
            for (size_t i = 0; i < achievements.size(); ++i) {
                const auto &ach = achievements[i];
                if (ach.max_progress > 0) st.has_progress_data = true;
                auto git = st.grades.find(ach.name);
                const int grade = (git != st.grades.end()) ? git->second : 0; // default bronze
                st.grade_total[grade]++;
                if (ach.achieved) {
                    st.unlocked++;
                    st.grade_unlocked[grade]++;
                    unlocked_idx.push_back(i);
                } else {
                    locked_idx.push_back(i);
                    if (ach.max_progress > 0) st.progress_idx.push_back(i);
                }
            }
            std::sort(st.progress_idx.begin(), st.progress_idx.end(),
                [this](size_t a, size_t b) {
                    float ra = (float)achievements[a].progress / (float)achievements[a].max_progress;
                    float rb = (float)achievements[b].progress / (float)achievements[b].max_progress;
                    if (ra != rb) return ra > rb;
                    return achievements[a].title < achievements[b].title;
                });
            std::sort(unlocked_idx.begin(), unlocked_idx.end(),
                [this](size_t a, size_t b) {
                    return achievements[a].unlock_time > achievements[b].unlock_time;
                });
            std::sort(locked_idx.begin(), locked_idx.end(),
                [this](size_t a, size_t b) {
                    const auto &aa = achievements[a];
                    const auto &bb = achievements[b];
                    float ra = aa.max_progress ? (float)aa.progress / (float)aa.max_progress : -1.0f;
                    float rb = bb.max_progress ? (float)bb.progress / (float)bb.max_progress : -1.0f;
                    if (ra != rb) return ra > rb;
                    return aa.unlock_percentage > bb.unlock_percentage;
                });
            st.recent_idx.assign(unlocked_idx.begin(),
                unlocked_idx.begin() + std::min<size_t>(unlocked_idx.size(), 6));
            st.ach_idx.clear();
            st.ach_idx.insert(st.ach_idx.end(), unlocked_idx.begin(), unlocked_idx.end());
            st.ach_idx.insert(st.ach_idx.end(), locked_idx.begin(), locked_idx.end());
        }
    }

    // --- clock (formatted once per second) ---
    {
        const time_t now_sec = std::time(nullptr);
        if ((long long)now_sec != st.clock_sec) {
            st.clock_sec = (long long)now_sec;
            struct tm local_tm{};
#ifdef _MSC_VER
            localtime_s(&local_tm, &now_sec);
#else
            localtime_r(&now_sec, &local_tm);
#endif
            char buf[64]{};
            std::strftime(buf, sizeof(buf), "%H:%M", &local_tm);
            st.clock_time = buf;
            static const char *weekdays[] = {"日", "月", "火", "水", "木", "金", "土"};
            snprintf(buf, sizeof(buf), "%d年%d月%d日（%s）",
                local_tm.tm_year + 1900, local_tm.tm_mon + 1, local_tm.tm_mday,
                weekdays[(local_tm.tm_wday >= 0 && local_tm.tm_wday <= 6) ? local_tm.tm_wday : 0]);
            st.clock_date = buf;
        }
    }

    // --- game title (cached) ---
    if (!st.title_loaded) {
        st.title_loaded = true;
        char name_buf[256]{};
        auto *applist = get_steam_client()->steam_applist;
        if (applist && applist->GetAppName(settings->get_local_game_id().AppID(), name_buf, sizeof(name_buf)) > 0 && name_buf[0]) {
            st.game_title = name_buf;
        } else {
            // GetAppName is a stub in this fork; fall back to the exe name.
            std::string exe_path = get_full_exe_path();
            size_t slash = exe_path.find_last_of("/\\");
            std::string exe_name = (slash == std::string::npos) ? exe_path : exe_path.substr(slash + 1);
            size_t dot = exe_name.rfind('.');
            if (dot != std::string::npos && dot > 0) exe_name = exe_name.substr(0, dot);
            st.game_title = exe_name.empty() ? "Goldberg Overlay" : exe_name;
        }
    }

    const float fade = [&]() {
        float t = (float)(now_ms() - st.fade_start_ms) / 180.0f;
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        return t * t * (3.0f - 2.0f * t); // smoothstep
    }();

    // colors (alpha scaled by the master transparency setting / fade)
    const float bg_a = pcfg.home_alpha;
    auto COL = [](int r, int g, int b, int a) { return IM_COL32(r, g, b, a); };
    auto dim_col = COL(5, 12, 34, (int)(235.0f * bg_a));
    auto card_col = [&](float fade_a) {
        return COL(26, 46, 92, (int)((120.0f + 110.0f * bg_a) * fade_a));
    };
    auto edge_col = [&](float fade_a) { return COL(255, 255, 255, (int)(64.0f * fade_a)); };
    auto text_col = [&](float fade_a) { return COL(245, 248, 255, (int)(255.0f * fade_a)); };
    auto sub_col = [&](float fade_a) { return COL(175, 195, 230, (int)(255.0f * fade_a)); };
    auto accent_col = [&](float fade_a) { return COL(90, 180, 255, (int)(255.0f * fade_a)); };

    ImGui::PushFont(font_default);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(X(8.0f), Y(8.0f)));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(1.0f, 1.0f, 1.0f, 0.10f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.35f, 0.60f, 1.0f, 0.45f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.27f, 0.55f, 0.94f, 0.75f));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(1.0f, 1.0f, 1.0f, 0.14f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(1.0f, 1.0f, 1.0f, 0.22f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(1.0f, 1.0f, 1.0f, 0.30f));
    ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(0.55f, 0.78f, 1.0f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_CheckMark, ImVec4(0.55f, 0.78f, 1.0f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.96f, 0.97f, 1.0f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(1.0f, 1.0f, 1.0f, 0.35f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(1.0f, 1.0f, 1.0f, 0.55f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ImVec4(1.0f, 1.0f, 1.0f, 0.75f));
    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.27f, 0.55f, 0.94f, 0.55f));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.35f, 0.60f, 1.0f, 0.45f));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0.27f, 0.55f, 0.94f, 0.75f));
    ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(1.0f, 1.0f, 1.0f, 0.25f));

    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(W, H), ImGuiCond_Always);
    bool home_open = true;
    const bool home_visible = ImGui::Begin("##home_ui", &home_open,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground |
        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing);
    if (home_visible) {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), dim_col);

        auto draw_text = [&](float x, float y, float size, ImU32 col, const std::string &text, int align = 0) {
            // align: 0=left 1=center 2=right (x is the anchor)
            const float px = size * sx;
            ImVec2 ts = font_default->CalcTextSizeA(px, 100000.0f, 0.0f, text.c_str());
            float tx = X(x);
            if (align == 1) tx -= ts.x * 0.5f;
            if (align == 2) tx -= ts.x;
            dl->AddText(font_default, px, ImVec2(tx, Y(y)), col, text.c_str());
        };
        // bold variant for headings/labels (font_ach_title is the bold font)
        auto draw_text_bold = [&](float x, float y, float size, ImU32 col, const std::string &text, int align = 0) {
            ImFont *bf = font_ach_title ? font_ach_title : font_default;
            const float px = size * sx;
            ImVec2 ts = bf->CalcTextSizeA(px, 100000.0f, 0.0f, text.c_str());
            float tx = X(x);
            if (align == 1) tx -= ts.x * 0.5f;
            if (align == 2) tx -= ts.x;
            dl->AddText(bf, px, ImVec2(tx, Y(y)), col, text.c_str());
        };
        auto draw_card = [&](float x, float y, float w, float h, float fade_a, bool selected, bool hovered) {
            ImVec2 p0(X(x), Y(y)), p1(X(x + w), Y(y + h));
            ImU32 fill = card_col(fade_a);
            if (selected) fill = COL(52, 96, 180, (int)((150.0f + 90.0f * bg_a) * fade_a));
            else if (hovered) fill = COL(40, 70, 132, (int)((140.0f + 90.0f * bg_a) * fade_a));
            dl->AddRectFilled(p0, p1, fill, 22.0f * sx);
            dl->AddRect(p0, p1, selected ? COL(140, 200, 255, (int)(210.0f * fade_a)) : edge_col(fade_a),
                        22.0f * sx, 0, 1.0f);
        };
        auto mouse_in = [&](float x, float y, float w, float h) {
            return io.MousePos.x >= X(x) && io.MousePos.x < X(x + w) &&
                   io.MousePos.y >= Y(y) && io.MousePos.y < Y(y + h);
        };
        auto draw_cup = [&](float cx, float cy, float s, ImU32 col) {
            auto Q = [&](float dx, float dy) { return ImVec2(X(cx + dx * s), Y(cy + dy * s)); };
            dl->AddQuadFilled(Q(-16, -24), Q(16, -24), Q(11, 2), Q(-11, 2), col);
            dl->PathArcTo(Q(-17, -13), 9.0f * sx * s, 1.57f, 4.71f, 24);
            dl->PathStroke(col, 0, 3.0f * sx * s);
            dl->PathArcTo(Q(17, -13), 9.0f * sx * s, -1.57f, 1.57f, 24);
            dl->PathStroke(col, 0, 3.0f * sx * s);
            dl->AddRectFilled(Q(-3, 2), Q(3, 14), col);
            dl->AddRectFilled(Q(-13, 14), Q(13, 19), col);
        };
        auto grade_color = [&](int grade, float fade_a) {
            switch (grade) {
                case 3: return COL(170, 220, 255, (int)(255.0f * fade_a));
                case 2: return COL(255, 196, 64, (int)(255.0f * fade_a));
                case 1: return COL(205, 215, 228, (int)(255.0f * fade_a));
                default: return COL(205, 127, 72, (int)(255.0f * fade_a));
            }
        };
        auto ach_grade = [&](const Overlay_Achievement &ach) {
            auto it = st.grades.find(ach.name);
            return (it != st.grades.end()) ? it->second : 0;
        };
        // Trophy rank icon image (selected set) centered at design
        // coords (cx, cy) with the given full size; falls back to the
        // drawn cup when the set is "drawn" or the PNG is unavailable.
        auto draw_rank_icon = [&](ImDrawList *target, float cx, float cy, float size,
                                  int grade, float fade_a, float cup_scale) {
            bool platinum_tint = false;
            unsigned long long tex = popup_cfg::trophy_icon_texture(
                _renderer, pcfg.trophy_icon_set, grade, &platinum_tint);
            if (tex) {
                const float half = size * 0.5f;
                const ImU32 tint = platinum_tint
                    ? COL(190, 225, 255, (int)(255.0f * fade_a))
                    : COL(255, 255, 255, (int)(255.0f * fade_a));
                target->AddImage(tex, ImVec2(X(cx - half), Y(cy - half)),
                                 ImVec2(X(cx + half), Y(cy + half)),
                                 ImVec2(0, 0), ImVec2(1, 1), tint);
            } else if (target == dl) {
                draw_cup(cx, cy, cup_scale, grade_color(grade, fade_a));
            } else {
                // child-window draw list (progress card): same cup shape
                const ImU32 cup = grade_color(grade, fade_a);
                auto Q = [&](float dx, float dy) {
                    return ImVec2(X(cx + dx * cup_scale), Y(cy + dy * cup_scale));
                };
                target->AddQuadFilled(Q(-16, -24), Q(16, -24), Q(11, 2), Q(-11, 2), cup);
                target->PathArcTo(Q(-17, -13), 9.0f * sx * cup_scale, 1.57f, 4.71f, 24);
                target->PathStroke(cup, 0, 3.0f * sx * cup_scale);
                target->PathArcTo(Q(17, -13), 9.0f * sx * cup_scale, -1.57f, 1.57f, 24);
                target->PathStroke(cup, 0, 3.0f * sx * cup_scale);
                target->AddRectFilled(Q(-3, 2), Q(3, 14), cup);
                target->AddRectFilled(Q(-13, 14), Q(13, 19), cup);
            }
        };
        // segmented control; returns true when the selection changed
        auto segmented = [&](const char *id, float x, float y, float w, float h,
                             const char *const *labels, int count, int &sel) {
            bool changed = false;
            const float gap = 6.0f;
            const float bw = (w - gap * (count - 1)) / count;
            ImGui::PushID(id);
            ImGui::PushFont(NULL, 19.0f * sx);
            for (int i = 0; i < count; ++i) {
                ImGui::SetCursorPos(ImVec2(X(x + i * (bw + gap)), Y(y)));
                const bool selected = (sel == i);
                if (selected) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.27f, 0.55f, 0.94f, 0.85f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.35f, 0.62f, 1.0f, 0.90f));
                }
                ImGui::PushID(i);
                if (ImGui::Button(labels[i], ImVec2(X(bw), Y(h))) && sel != i) {
                    sel = i;
                    changed = true;
                }
                ImGui::PopID();
                if (selected) ImGui::PopStyleColor(2);
            }
            ImGui::PopFont();
            ImGui::PopID();
            return changed;
        };
        // labelled slider; returns true on edit end (for saving)
        auto slider_float = [&](const char *id, float x, float y, float w,
                                const char *label, float *value, float vmin, float vmax,
                                const char *fmt, const std::string &value_text) {
            draw_text_bold(x, y, 21.0f, text_col(fade), label);
            draw_text(x + w, y, 20.0f, sub_col(fade), value_text, 2);
            ImGui::PushID(id);
            ImGui::SetCursorPos(ImVec2(X(x), Y(y + 34.0f)));
            ImGui::PushItemWidth(X(w));
            ImGui::PushFont(NULL, 18.0f * sx);
            ImGui::SliderFloat("##slider", value, vmin, vmax, fmt);
            const bool done = ImGui::IsItemDeactivatedAfterEdit();
            ImGui::PopFont();
            ImGui::PopItemWidth();
            ImGui::PopID();
            return done;
        };
        auto slider_int = [&](const char *id, float x, float y, float w,
                              const char *label, int *value, int vmin, int vmax,
                              const std::string &value_text) {
            draw_text_bold(x, y, 21.0f, text_col(fade), label);
            draw_text(x + w, y, 20.0f, sub_col(fade), value_text, 2);
            ImGui::PushID(id);
            ImGui::SetCursorPos(ImVec2(X(x), Y(y + 34.0f)));
            ImGui::PushItemWidth(X(w));
            ImGui::PushFont(NULL, 18.0f * sx);
            ImGui::SliderInt("##slider", value, vmin, vmax, "%d");
            const bool done = ImGui::IsItemDeactivatedAfterEdit();
            ImGui::PopFont();
            ImGui::PopItemWidth();
            ImGui::PopID();
            return done;
        };
        auto preview_popup = [&]() {
            Overlay_Achievement ach{};
            ach.title = "プレビュー：トロフィー名";
            ach.description = "トロフィーを獲得しました！";
            ach.achieved = true;
            if (achievements.size()) {
                size_t rand_idx = common_helpers::rand_number(achievements.size() - 1);
                auto &rand_ach = achievements[rand_idx];
                try_load_ach_icon(rand_ach, true, settings->paginated_achievements_icons == 0);
                ach.icon = rand_ach.icon;
                ach.icon_gray = rand_ach.icon_gray;
                ach.name = rand_ach.name;
            }
            post_achievement_notification(ach, false);
        };
        // If a preview popup is currently showing, restart it so setting
        // changes reflect immediately instead of waiting for it to expire.
        auto refresh_preview_if_active = [&]() {
            bool active = false;
            for (auto &noti : notifications) {
                if ((notification_type)noti.type == notification_type::achievement &&
                    !noti.expired && noti.ach.has_value() &&
                    noti.ach->title.rfind("プレビュー", 0) == 0) {
                    noti.expired = true;
                    active = true;
                }
            }
            if (active) preview_popup();
        };

        // ---------- header ----------
        draw_text_bold(64, 42, 36.0f, text_col(1.0f), st.game_title);
        {
            char sub[64]{};
            snprintf(sub, sizeof(sub), "AppID: %u", settings->get_local_game_id().AppID());
            draw_text(64, 92, 20.0f, sub_col(1.0f), sub);
        }
        draw_text_bold(1704, 36, 48.0f, text_col(1.0f), st.clock_time, 2);
        draw_text(1704, 96, 21.0f, sub_col(1.0f), st.clock_date, 2);

        // ---------- left: trophy aggregate card ----------
        {
            const bool hovered = mouse_in(64, 184, 760, 330);
            draw_card(64, 184, 760, 330, 1.0f, st.screen == HomeScreen::AchList, hovered);
            draw_text_bold(104, 212, 30.0f, text_col(1.0f), "トロフィー");
            const int rate = st.total > 0 ? (int)(100.0f * st.unlocked / st.total + 0.5f) : 0;
            char buf[64]{};
            snprintf(buf, sizeof(buf), "達成率 %d%%", rate);
            draw_text(784, 218, 24.0f, accent_col(1.0f), buf, 2);
            dl->AddRectFilled(ImVec2(X(104), Y(268)), ImVec2(X(784), Y(282)),
                              COL(255, 255, 255, 46), 7.0f * sx);
            if (st.total > 0 && st.unlocked > 0) {
                dl->AddRectFilled(ImVec2(X(104), Y(268)),
                                  ImVec2(X(104.0f + 680.0f * st.unlocked / st.total), Y(282)),
                                  accent_col(1.0f), 7.0f * sx);
            }
            snprintf(buf, sizeof(buf), "%d / %d 獲得", st.unlocked, st.total);
            draw_text(104, 294, 20.0f, sub_col(1.0f), buf);
            static const char *grade_labels[] = {"ゴールド", "シルバー", "ブロンズ"};
            static const int grade_order[] = {2, 1, 0};
            for (int i = 0; i < 3; ++i) {
                const int grade = grade_order[i];
                const float gx = 104.0f + i * 232.0f;
                dl->AddRectFilled(ImVec2(X(gx), Y(348)), ImVec2(X(gx + 208), Y(476)),
                                  COL(255, 255, 255, 22), 18.0f * sx);
                dl->AddRect(ImVec2(X(gx), Y(348)), ImVec2(X(gx + 208), Y(476)),
                            edge_col(1.0f), 18.0f * sx, 0, 1.0f);
                draw_rank_icon(dl, gx + 104, 386, 62.0f, grade, 1.0f, 1.0f);
                snprintf(buf, sizeof(buf), "%d / %d", st.grade_unlocked[grade], st.grade_total[grade]);
                draw_text(gx + 104, 418, 26.0f, text_col(1.0f), buf, 1);
                draw_text(gx + 104, 448, 18.0f, sub_col(1.0f), grade_labels[i], 1);
            }
            if (hovered && ImGui::IsMouseClicked(0)) {
                set_screen(HomeScreen::AchList);
            }
        }

        // ---------- left: progress card, or recent trophies fallback ----------
        // Manual toggle (top-right of the card header) overrides the
        // auto choice and persists as home_lower_card in popup_settings.ini.
        const bool show_progress_card = pcfg.home_lower_card == 1 ||
            (pcfg.home_lower_card < 0 && st.has_progress_data);
        const float toggle_x = 668.0f, toggle_y = 562.0f;
        const float toggle_w = 116.0f, toggle_h = 40.0f;
        auto draw_lower_card_toggle = [&]() {
            ImGui::SetCursorPos(ImVec2(X(toggle_x), Y(toggle_y)));
            ImGui::PushFont(NULL, 19.0f * sx);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 12.0f * sx);
            if (ImGui::Button(show_progress_card ? "最近へ##home_lower_toggle"
                                                 : "進捗へ##home_lower_toggle",
                              ImVec2(X(toggle_w), Y(toggle_h)))) {
                pcfg.home_lower_card = show_progress_card ? 0 : 1;
                popup_cfg::save();
            }
            ImGui::PopStyleVar();
            ImGui::PopFont();
        };
        const bool toggle_hovered = mouse_in(toggle_x, toggle_y, toggle_w, toggle_h);
        if (!show_progress_card) {
            // The game provides no progress stats: show recently unlocked
            // trophies instead. Click behaves like the aggregate card.
            const bool hovered = mouse_in(64, 542, 760, 386);
            draw_card(64, 542, 760, 386, 1.0f, st.screen == HomeScreen::AchList, hovered);
            draw_text_bold(104, 570, 30.0f, text_col(1.0f), "最近獲得したトロフィー");
            draw_lower_card_toggle();
            if (st.recent_idx.empty()) {
                draw_text(104, 640, 20.0f, sub_col(1.0f), "まだ獲得したトロフィーはありません");
            }
            for (size_t i = 0; i < st.recent_idx.size(); ++i) {
                const auto &ach = achievements[st.recent_idx[i]];
                const float ry = 626.0f + 46.0f * (float)i;
                draw_rank_icon(dl, 128, ry + 16, 38.0f, ach_grade(ach), 1.0f, 0.62f);
                dl->PushClipRect(ImVec2(X(166), Y(ry)), ImVec2(X(560), Y(ry + 34)), true);
                draw_text(166, ry, 23.0f, text_col(1.0f), ach.title);
                dl->PopClipRect();
                if (ach.unlock_time > 0) {
                    char date_buf[64]{};
                    time_t unlock_time = (time_t)ach.unlock_time;
                    struct tm unlock_tm{};
#ifdef _MSC_VER
                    localtime_s(&unlock_tm, &unlock_time);
#else
                    localtime_r(&unlock_time, &unlock_tm);
#endif
                    if (std::strftime(date_buf, sizeof(date_buf), "%Y/%m/%d %H:%M", &unlock_tm)) {
                        draw_text(784, ry + 2, 20.0f, sub_col(1.0f), date_buf, 2);
                    }
                }
            }
            if (hovered && !toggle_hovered && ImGui::IsMouseClicked(0)) {
                set_screen(HomeScreen::AchList);
            }
        } else
        {
            const bool hovered = mouse_in(64, 542, 760, 386);
            draw_card(64, 542, 760, 386, 1.0f, st.screen == HomeScreen::Progress, hovered);
            draw_text_bold(104, 570, 30.0f, text_col(1.0f), "あと少しで取れるトロフィー");
            draw_lower_card_toggle();
            ImGui::SetCursorPos(ImVec2(X(84), Y(624)));
            if (ImGui::BeginChild("##home_progress", ImVec2(X(720), Y(288)), false,
                    ImGuiWindowFlags_NoScrollbar)) {
                ImDrawList *cdl = ImGui::GetWindowDrawList();
                const ImVec2 origin = ImGui::GetWindowPos();
                const float scroll = ImGui::GetScrollY();
                const float row_h = 74.0f;
                ImGui::Dummy(ImVec2(X(700), Y(row_h * (float)st.progress_idx.size())));
                cdl->PushClipRect(origin, ImVec2(origin.x + X(720), origin.y + Y(288)), true);
                for (size_t i = 0; i < st.progress_idx.size(); ++i) {
                    const auto &ach = achievements[st.progress_idx[i]];
                    const float ry = 624.0f + row_h * (float)i - scroll / sy;
                    if (ry + row_h < 624.0f || ry > 912.0f) continue;
                    auto P = [&](float x, float y) { return ImVec2(X(x), Y(y)); };
                    draw_rank_icon(cdl, 128.0f, ry + 24.0f, 38.0f, ach_grade(ach), 1.0f, 0.62f);
                    // title / description (clipped to the text column)
                    cdl->PushClipRect(P(166, ry), P(452, ry + 62), true);
                    cdl->AddText(font_default, 23.0f * sx, P(166, ry), text_col(1.0f), ach.title.c_str());
                    {
                        std::string pdesc = ach.description;
                        const auto &pmeta = popup_cfg::trophy_metadata(
                            settings->get_local_game_id().AppID());
                        auto pit = pmeta.find(ach.name);
                        if (pit != pmeta.end() && !pit->second.description.empty()) {
                            pdesc = pit->second.description;
                        }
                        if (pdesc == "hidden achievement" ||
                            pdesc == "トロフィーを獲得しました！") {
                            pdesc.clear();
                        }
                        if (!pdesc.empty()) {
                            cdl->AddText(font_default, 18.0f * sx, P(166, ry + 34),
                                         sub_col(1.0f), pdesc.c_str());
                        }
                    }
                    cdl->PopClipRect();
                    const float rate = ach.max_progress
                        ? (float)ach.progress / (float)ach.max_progress : 0.0f;
                    char buf[32]{};
                    snprintf(buf, sizeof(buf), "%d%%", (int)(rate * 100.0f + 0.5f));
                    ImVec2 ts = font_default->CalcTextSizeA(22.0f * sx, 100000.0f, 0.0f, buf);
                    cdl->AddText(font_default, 22.0f * sx, ImVec2(X(784) - ts.x, Y(ry + 2)),
                                 accent_col(1.0f), buf);
                    cdl->AddRectFilled(P(470, ry + 42), P(784, ry + 52),
                                       COL(255, 255, 255, 46), 5.0f * sx);
                    if (rate > 0.0f) {
                        cdl->AddRectFilled(P(470, ry + 42), P(470.0f + 314.0f * rate, ry + 52),
                                           accent_col(1.0f), 5.0f * sx);
                    }
                }
                if (st.progress_idx.empty()) {
                    cdl->AddText(font_default, 20.0f * sx, ImVec2(X(104), Y(640)),
                                 sub_col(1.0f), "進捗のあるトロフィーはありません");
                }
                cdl->PopClipRect();
            }
            ImGui::EndChild();
            if (hovered && !toggle_hovered && ImGui::IsMouseClicked(0)) {
                set_screen(HomeScreen::Progress);
            }
        }


        // Clicking empty area (outside every card/panel) in a detail
        // screen returns to the initial screen. Guarded so panel/tile/
        // control clicks, open popups, legacy windows and showing
        // notifications (incl. popup preview) never trigger it.
        {
            const bool on_empty = !mouse_in(64, 184, 760, 330) &&
                                  !mouse_in(64, 542, 760, 386) &&
                                  !mouse_in(856, 184, 848, 744);
            const bool blocked = show_settings || show_user_info ||
                show_notification_history || st.show_friends_window ||
                show_screenshots_window ||
                ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
            if (ImGui::IsMouseClicked(0)) {
                // Arm only when the press itself starts on empty area in
                // a detail screen; presses on panels/controls disarm.
                st.blank_press_armed = st.screen != HomeScreen::Home &&
                                       on_empty && !blocked;
            }
            if (ImGui::IsMouseReleased(0)) {
                if (st.blank_press_armed && st.screen != HomeScreen::Home &&
                    on_empty && !blocked) {
                    bool notification_showing = false;
                    for (auto &noti : notifications) {
                        if (!noti.expired) { notification_showing = true; break; }
                    }
                    if (!notification_showing) {
                        set_screen(HomeScreen::Home);
                    }
                }
                st.blank_press_armed = false;
            }
        }

        // ---------- right pane ----------
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, fade < 0.01f ? 0.01f : fade);
        if (st.screen == HomeScreen::Home) {
            struct Tile { const char *title; const char *desc; HomeScreen screen; };
            static const Tile tiles[] = {
                {"ポップアップ設定", "デザイン・アニメーション・音・フォント", HomeScreen::Popup},
                {"コントローラー振動設定", "強さ・最小持続時間", HomeScreen::Rumble},
                {"マスター設定", "透過度・言語・表示の切り替え", HomeScreen::Master},
                {"その他", "ユーザー情報・フレンド・通知履歴など", HomeScreen::Other},
            };
            for (int i = 0; i < 4; ++i) {
                const float ty = 184.0f + i * 128.0f;
                const bool hovered = mouse_in(856, ty, 848, 108);
                draw_card(856, ty, 848, 108, fade, false, hovered);
                dl->AddCircle(ImVec2(X(932), Y(ty + 54)), 26.0f * sx, text_col(fade), 48, 2.5f * sx);
                draw_text(932, ty + 38, 30.0f, text_col(fade), "›", 1);
                draw_text_bold(990, ty + 22, 30.0f, text_col(fade), tiles[i].title);
                draw_text(990, ty + 64, 20.0f, sub_col(fade), tiles[i].desc);
                if (hovered && ImGui::IsMouseClicked(0)) {
                    set_screen(tiles[i].screen);
                }
            }
            // playtime + exit
            draw_card(856, 716, 848, 212, fade, false, false);
            draw_text_bold(896, 744, 22.0f, sub_col(fade), "プレイ時間");
            {
                // session time only, in-memory (no disk writes)
                const long long elapsed_sec =
                    (now_ms() - session_start_ms()) / 1000;
                char buf[64]{};
                snprintf(buf, sizeof(buf), "セッション %lld:%02lld:%02lld",
                    elapsed_sec / 3600, (elapsed_sec / 60) % 60, elapsed_sec % 60);
                draw_text_bold(896, 780, 28.0f, text_col(fade), buf);
            }
            draw_text(896, 852, 20.0f, sub_col(fade), "Shift + Tab で閉じる");
            ImGui::SetCursorPos(ImVec2(X(1180), Y(836)));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 18.0f * sx);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.85f, 0.16f, 0.16f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.96f, 0.27f, 0.27f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.72f, 0.10f, 0.10f, 1.0f));
            ImGui::PushFont(font_ach_title ? font_ach_title : NULL, 29.0f * sx);
            if (ImGui::Button("ゲームを終了する##home_exit", ImVec2(X(484), Y(64)))) {
                PRINT_DEBUG("exit game button clicked");
#ifdef __WINDOWS__
                ExitProcess(0);
#else
                std::_Exit(0);
#endif
            }
            ImGui::PopFont();
            ImGui::PopStyleColor(3);
            ImGui::PopStyleVar();
        } else {
            // detail pane background + back affordance + title
            draw_card(856, 184, 848, 744, fade, false, false);
            const char *detail_title = "";
            switch (st.screen) {
                case HomeScreen::AchList: detail_title = "実績一覧"; break;
                case HomeScreen::Progress: detail_title = "トロフィー進捗"; break;
                case HomeScreen::Popup: detail_title = "ポップアップ設定"; break;
                case HomeScreen::Rumble: detail_title = "コントローラー振動設定"; break;
                case HomeScreen::Master: detail_title = "マスター設定"; break;
                case HomeScreen::Other: detail_title = "その他"; break;
                default: break;
            }
            ImGui::SetCursorPos(ImVec2(X(896), Y(208)));
            ImGui::PushFont(NULL, 20.0f * sx);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 1.0f, 1.0f, 0.12f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.78f, 1.0f, 1.0f));
            if (ImGui::Button("‹ 戻る##home_back", ImVec2(X(120), Y(36)))) {
                set_screen(HomeScreen::Home);
            }
            ImGui::PopStyleColor(3);
            ImGui::PopFont();
            draw_text_bold(896, 252, 32.0f, text_col(fade), detail_title);

            if (st.screen == HomeScreen::AchList || st.screen == HomeScreen::Progress) {
                const auto &list = (st.screen == HomeScreen::AchList) ? st.ach_idx : st.progress_idx;
                ImGui::SetCursorPos(ImVec2(X(896), Y(306)));
                if (ImGui::BeginChild("##home_ach_list", ImVec2(X(768), Y(596)), false)) {
                    ImGui::PushFont(NULL, 20.0f * sx);
                    const auto &meta_map = popup_cfg::trophy_metadata(
                        settings->get_local_game_id().AppID());
                    for (size_t idx : list) {
                        auto &ach = achievements[idx];
                        const bool achieved = ach.achieved;
                        auto mit = meta_map.find(ach.name);
                        const bool meta_hidden = mit != meta_map.end() &&
                            mit->second.has_hidden && mit->second.hidden;
                        const bool hidden_ach = (ach.hidden || meta_hidden) && !achieved;
                        const bool hidden = hidden_ach &&
                            !st.revealed_hidden.count(ach.name);
                        // description: metadata first, placeholder texts hidden
                        std::string desc = ach.description;
                        if (mit != meta_map.end() && !mit->second.description.empty()) {
                            desc = mit->second.description;
                        }
                        if (desc == "hidden achievement" ||
                            desc == "トロフィーを獲得しました！") {
                            desc.clear();
                        }
                        try_load_ach_icon(ach, achieved, settings->paginated_achievements_icons == 0);
                        ImGui::PushID((int)idx);
                        const ImVec2 row_start = ImGui::GetCursorScreenPos();
                        auto &icon_rsrc = achieved ? ach.icon : ach.icon_gray;
                        if (!hidden && icon_rsrc && icon_rsrc->GetResourceId() != 0) {
                            ImGui::Image(icon_rsrc->GetResourceId(), ImVec2(X(56), Y(56)));
                            ImGui::SameLine();
                        } else {
                            ImGui::Dummy(ImVec2(X(56), Y(56)));
                            ImGui::SameLine();
                        }
                        ImGui::BeginGroup();
                        {
                            // small rank icon (gold/silver/bronze) left of title
                            ImDrawList *rdl = ImGui::GetWindowDrawList();
                            const ImVec2 tp = ImGui::GetCursorScreenPos();
                            bool platinum_tint = false;
                            unsigned long long rank_tex = popup_cfg::trophy_icon_texture(
                                _renderer, pcfg.trophy_icon_set, ach_grade(ach), &platinum_tint);
                            if (rank_tex) {
                                const ImU32 tint = platinum_tint
                                    ? COL(190, 225, 255, (int)(255.0f * fade))
                                    : COL(255, 255, 255, (int)(255.0f * fade));
                                rdl->AddImage(rank_tex, tp,
                                              ImVec2(tp.x + X(32), tp.y + Y(32)),
                                              ImVec2(0, 0), ImVec2(1, 1), tint);
                            } else {
                                const ImU32 cup = grade_color(ach_grade(ach), fade);
                                const float cx = tp.x + X(15), cy = tp.y + Y(15), cs = 0.55f;
                                auto Q = [&](float dx, float dy) {
                                    return ImVec2(cx + X(dx * cs), cy + Y(dy * cs));
                                };
                                rdl->AddQuadFilled(Q(-16, -24), Q(16, -24), Q(11, 2), Q(-11, 2), cup);
                                rdl->PathArcTo(Q(-17, -13), 9.0f * sx * cs, 1.57f, 4.71f, 24);
                                rdl->PathStroke(cup, 0, 3.0f * sx * cs);
                                rdl->PathArcTo(Q(17, -13), 9.0f * sx * cs, -1.57f, 1.57f, 24);
                                rdl->PathStroke(cup, 0, 3.0f * sx * cs);
                                rdl->AddRectFilled(Q(-3, 2), Q(3, 14), cup);
                                rdl->AddRectFilled(Q(-13, 14), Q(13, 19), cup);
                            }
                            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + X(38));
                        }
                        if (hidden) {
                            ImGui::PushFont(font_ach_title ? font_ach_title : NULL, 21.0f * sx);
                            ImGui::Text("%s", "隠しトロフィー");
                            ImGui::PopFont();
                            ImGui::SameLine();
                            ImGui::TextDisabled("未獲得");
                            ImGui::TextDisabled("クリックで表示");
                        } else {
                            ImGui::PushFont(font_ach_title ? font_ach_title : NULL, 21.0f * sx);
                            ImGui::Text("%s", ach.title.c_str());
                            ImGui::PopFont();
                            ImGui::SameLine();
                            char buf[64]{};
                            if (achieved) {
                                char date_buf[64]{};
                                time_t unlock_time = (time_t)ach.unlock_time;
                                struct tm unlock_tm{};
#ifdef _MSC_VER
                                localtime_s(&unlock_tm, &unlock_time);
#else
                                localtime_r(&unlock_time, &unlock_tm);
#endif
                                if (!std::strftime(date_buf, sizeof(date_buf), "%Y/%m/%d %H:%M", &unlock_tm)) {
                                    date_buf[0] = '\0';
                                }
                                snprintf(buf, sizeof(buf), "獲得済み %s", date_buf);
                                ImGui::TextColored(ImVec4(0.55f, 0.95f, 0.65f, 1.0f), "%s", buf);
                            } else if (ach.max_progress > 0) {
                                snprintf(buf, sizeof(buf), "%u / %u（%d%%）", ach.progress, ach.max_progress,
                                    (int)(100.0f * ach.progress / ach.max_progress + 0.5f));
                                ImGui::TextColored(ImVec4(0.55f, 0.78f, 1.0f, 1.0f), "%s", buf);
                            } else {
                                ImGui::TextDisabled("未獲得");
                            }
                            if (!desc.empty()) {
                                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + X(680));
                                ImGui::TextWrapped("%s", desc.c_str());
                                ImGui::PopTextWrapPos();
                            }
                            if (!achieved && ach.max_progress > 0 && ach.progress < ach.max_progress) {
                                ImGui::ProgressBar((float)ach.progress / (float)ach.max_progress,
                                                   ImVec2(X(640), Y(14)), "");
                            }
                        }
                        ImGui::EndGroup();
                        const ImVec2 row_end = ImGui::GetCursorScreenPos();
                        if (hidden_ach && ImGui::IsMouseHoveringRect(
                                row_start, ImVec2(row_start.x + X(740), row_end.y)) &&
                            ImGui::IsMouseClicked(0)) {
                            // click toggles: reveal <-> re-hide
                            if (st.revealed_hidden.count(ach.name)) {
                                st.revealed_hidden.erase(ach.name);
                            } else {
                                st.revealed_hidden.insert(ach.name);
                            }
                        }
                        ImGui::Separator();
                        ImGui::PopID();
                    }
                    if (list.empty()) {
                        ImGui::TextDisabled("表示できるトロフィーはありません");
                    }
                    ImGui::PopFont();
                }
                ImGui::EndChild();
            } else if (st.screen == HomeScreen::Popup) {
                // preview button (top-right of the detail pane)
                ImGui::SetCursorPos(ImVec2(X(1400), Y(244)));
                ImGui::PushFont(NULL, 20.0f * sx);
                if (ImGui::Button("プレビュー##home_popup_preview", ImVec2(X(264), Y(48)))) {
                    preview_popup();
                }
                ImGui::PopFont();
                static const char *tab_labels[] = {"基本", "フォント"};
                if (segmented("home_popup_tab", 896, 306, 368, 42, tab_labels, 2, st.popup_tab)) {
                    // tab switch only, nothing to save
                }
                if (st.popup_tab == 0) {
                    // dropdown selectors in a compact two-column grid
                    // (デザイン|アニメーション, 表示位置|通知サウンド below)
                    auto combo_at = [&](const char *id, float x, float y, float w,
                                        const char *label,
                                        const char *const *labels, int count, int &sel) {
                        draw_text_bold(x, y, 21.0f, text_col(fade), label);
                        ImGui::SetCursorPos(ImVec2(X(x), Y(y + 34.0f)));
                        ImGui::PushItemWidth(X(w));
                        ImGui::PushFont(NULL, 20.0f * sx);
                        const bool changed = ImGui::Combo(id, &sel, labels, count);
                        ImGui::PopFont();
                        ImGui::PopItemWidth();
                        return changed;
                    };
                    static const char *design_labels[] = {
                        "HUD", "軌道リング", "通知・明", "通知・暗", "PS4風"
                    };
                    if (combo_at("##home_popup_design", 896, 372, 368, "デザイン", design_labels, 5, pcfg.design)) {
                        popup_cfg::save();
                        refresh_preview_if_active();
                    }
                    static const char *anim_labels[] = {"スライド", "フェード", "拡大", "なし"};
                    if (combo_at("##home_popup_anim", 1296, 372, 368, "アニメーション", anim_labels, 4, pcfg.animation)) {
                        popup_cfg::save();
                        refresh_preview_if_active();
                    }
                    static const char *pos_labels[] = {"左上", "右上", "左下", "右下"};
                    if (combo_at("##home_popup_pos", 896, 466, 368, "表示位置", pos_labels, 4, pcfg.position)) {
                        popup_cfg::save();
                        refresh_preview_if_active();
                    }
                    {
                        char buf[32]{};
                        snprintf(buf, sizeof(buf), "%.1f秒", pcfg.duration_sec);
                        if (slider_float("home_popup_duration", 896, 560, 368, "表示時間",
                                &pcfg.duration_sec, 2.0f, 15.0f, "%.1f", buf)) {
                            popup_cfg::save();
                            refresh_preview_if_active();
                        }
                        float opacity_pct = pcfg.opacity * 100.0f;
                        snprintf(buf, sizeof(buf), "%.0f%%", opacity_pct);
                        const bool done = slider_float("home_popup_opacity", 1296, 560, 368, "背景の透過率",
                                &opacity_pct, 0.0f, 100.0f, "%.0f", buf);
                        pcfg.opacity = opacity_pct / 100.0f;
                        if (done) { popup_cfg::save(); refresh_preview_if_active(); }
                        float scale_pct = pcfg.scale * 100.0f;
                        snprintf(buf, sizeof(buf), "%.0f%%", scale_pct);
                        const bool done2 = slider_float("home_popup_scale", 896, 648, 368, "大きさ",
                                &scale_pct, 70.0f, 150.0f, "%.0f", buf);
                        pcfg.scale = scale_pct / 100.0f;
                        if (done2) { popup_cfg::save(); refresh_preview_if_active(); }
                        snprintf(buf, sizeof(buf), "%.0f", pcfg.orbital_hue);
                        if (slider_float("home_popup_hue", 1296, 648, 260, "オービタルの色相",
                                &pcfg.orbital_hue, 0.0f, 360.0f, "%.0f", buf)) {
                            popup_cfg::save();
                            refresh_preview_if_active();
                        }
                        ImGui::SetCursorPos(ImVec2(X(1572), Y(678)));
                        ImGui::PushFont(NULL, 17.0f * sx);
                        if (ImGui::Button("リセット##home_hue_reset", ImVec2(X(92), Y(36)))) {
                            pcfg.orbital_hue = popup_cfg::orbital_default_hue;
                            popup_cfg::save();
                            refresh_preview_if_active();
                        }
                        ImGui::PopFont();
                    }
                    // notification sound beside 表示位置; audition/refresh
                    // buttons and the volume slider get their own roomy rows
                    draw_text_bold(1296, 466, 21.0f, text_col(fade), "通知サウンド");
                    static std::vector<std::string> sound_files;
                    static bool sound_files_loaded = false;
                    if (!sound_files_loaded) {
                        sound_files = popup_cfg::scan_sounds();
                        sound_files_loaded = true;
                    }
                    std::vector<std::string> sound_labels;
                    sound_labels.push_back("デフォルト（今までの音）");
                    sound_labels.push_back("なし（無音）");
                    for (const auto &name : sound_files) sound_labels.push_back(name);
                    int sound_idx = 0;
                    if (pcfg.sound == "none") {
                        sound_idx = 1;
                    } else if (!pcfg.sound.empty()) {
                        sound_idx = -1;
                        for (size_t i = 0; i < sound_files.size(); ++i) {
                            if (sound_files[i] == pcfg.sound) sound_idx = (int)i + 2;
                        }
                        if (sound_idx < 0) {
                            sound_labels.push_back(pcfg.sound);
                            sound_idx = (int)sound_labels.size() - 1;
                        }
                    }
                    std::vector<const char*> sound_label_ptrs;
                    for (const auto &label : sound_labels) sound_label_ptrs.push_back(label.c_str());
                    auto play_current_sound = [&]() {
                        auto wav_data = wav_files.find("overlay_achievement_notification.wav");
                        const std::vector<char> *default_data =
                            (wav_files.end() != wav_data && wav_data->second.size()) ? &wav_data->second : nullptr;
                        popup_cfg::play_selected(default_data);
                    };
                    ImGui::SetCursorPos(ImVec2(X(1296), Y(500)));
                    ImGui::PushItemWidth(X(368));
                    ImGui::PushFont(NULL, 19.0f * sx);
                    if (ImGui::Combo("##home_popup_sound", &sound_idx,
                            sound_label_ptrs.data(), (int)sound_label_ptrs.size())) {
                        if (sound_idx == 0) pcfg.sound = "";
                        else if (sound_idx == 1) pcfg.sound = "none";
                        else if (sound_idx - 2 < (int)sound_files.size()) pcfg.sound = sound_files[sound_idx - 2];
                        popup_cfg::save();
                        play_current_sound();
                        refresh_preview_if_active();
                    }
                    ImGui::SetCursorPos(ImVec2(X(1296), Y(756)));
                    if (ImGui::Button("試聴##home_sound_preview", ImVec2(X(150), Y(44)))) {
                        play_current_sound();
                    }
                    ImGui::SetCursorPos(ImVec2(X(1462), Y(756)));
                    if (ImGui::Button("一覧を更新##home_sound_refresh", ImVec2(X(202), Y(44)))) {
                        sound_files = popup_cfg::scan_sounds();
                    }
                    ImGui::PopFont();
                    ImGui::PopItemWidth();
                    {
                        char buf[32]{};
                        snprintf(buf, sizeof(buf), "%d%%", pcfg.volume);
                        if (slider_int("home_popup_volume", 896, 736, 368, "音量",
                                &pcfg.volume, 0, 100, buf)) {
                            popup_cfg::save();
                            play_current_sound();
                        }
                    }
                    draw_text(896, 824, 16.0f, sub_col(fade),
                        "音声ファイルは共通フォルダの notification_sounds に入れてください");
                } else {
                    // font tab (per-design values)
                    auto &fset = pcfg.fonts[pcfg.design];
                    static const char *design_labels[] = {
                        "HUDサークル", "オービタル・リング",
                        "スマホ通知風・ライト", "スマホ通知風・ダーク", "PS4風"
                    };
                    {
                        char buf[128]{};
                        snprintf(buf, sizeof(buf), "現在のデザイン：%s（デザインごとに保存されます）",
                            design_labels[pcfg.design]);
                        draw_text(896, 372, 20.0f, text_col(fade), buf);
                    }
                    char buf[32]{};
                    snprintf(buf, sizeof(buf), "%.0f", fset.top_size);
                    if (slider_float("home_font_top_size", 896, 424, 768, "上段の文字サイズ",
                            &fset.top_size, 18.0f, 36.0f, "%.0f", buf)) { popup_cfg::save(); refresh_preview_if_active(); }
                    snprintf(buf, sizeof(buf), "%.0f", fset.bottom_size);
                    if (slider_float("home_font_bottom_size", 896, 504, 768, "下段の文字サイズ",
                            &fset.bottom_size, 14.0f, 28.0f, "%.0f", buf)) { popup_cfg::save(); refresh_preview_if_active(); }
                    snprintf(buf, sizeof(buf), "%.0f", fset.top_offset);
                    if (slider_float("home_font_top_offset", 896, 584, 768, "上段の上下位置",
                            &fset.top_offset, -10.0f, 15.0f, "%.0f", buf)) { popup_cfg::save(); refresh_preview_if_active(); }
                    snprintf(buf, sizeof(buf), "%.0f", fset.bottom_offset);
                    if (slider_float("home_font_bottom_offset", 896, 664, 768, "下段の上下位置",
                            &fset.bottom_offset, -10.0f, 15.0f, "%.0f", buf)) { popup_cfg::save(); refresh_preview_if_active(); }
                    ImGui::SetCursorPos(ImVec2(X(896), Y(756)));
                    ImGui::PushFont(NULL, 19.0f * sx);
                    if (ImGui::Button("フォント設定をリセット##home_font_reset", ImVec2(X(368), Y(44)))) {
                        fset = popup_cfg::default_font_settings(pcfg.design);
                        popup_cfg::save();
                    }
                    ImGui::PopFont();
                }
            } else if (st.screen == HomeScreen::Rumble) {
                auto rumble_path = [](const char *name) {
                    return popup_cfg::shared_dir() + name;
                };
                auto read_rumble = [&](const char *name, int fallback, int vmin, int vmax) {
                    std::ifstream in(std::filesystem::u8path(rumble_path(name)));
                    if (!in) return fallback;
                    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                    try {
                        int v = std::stoi(text);
                        if (v < vmin) v = vmin;
                        if (v > vmax) v = vmax;
                        return v;
                    } catch (...) {
                        return fallback;
                    }
                };
                auto write_rumble = [&](const char *name, int value) {
                    std::error_code ec;
                    std::filesystem::create_directories(
                        std::filesystem::u8path(popup_cfg::shared_dir()), ec);
                    std::ofstream out(std::filesystem::u8path(rumble_path(name)),
                        std::ios::trunc);
                    if (out) out << value << "\n";
                };
                if (!st.rumble_loaded) {
                    st.rumble_loaded = true;
                    popup_cfg::migrate_custom_settings_once();
                    st.rumble_multiplier = read_rumble("rumble_vibration_multiplier.txt", 100, 0, 3200);
                    st.rumble_min_duration = read_rumble("rumble_min_duration_ms.txt", 250, 0, 1000);
                    st.rumble_haptic = read_rumble("rumble_haptic_strength.txt", 60, 0, 100);
                }
                char buf[32]{};
                snprintf(buf, sizeof(buf), "%d", st.rumble_multiplier);
                if (slider_int("home_rumble_multiplier", 896, 340, 768, "振動の強さ（倍率）",
                        &st.rumble_multiplier, 0, 200, buf)) {
                    write_rumble("rumble_vibration_multiplier.txt", st.rumble_multiplier);
                }
                snprintf(buf, sizeof(buf), "%d ms", st.rumble_min_duration);
                if (slider_int("home_rumble_min_duration", 896, 440, 768, "最小持続時間",
                        &st.rumble_min_duration, 0, 1000, buf)) {
                    write_rumble("rumble_min_duration_ms.txt", st.rumble_min_duration);
                }
                snprintf(buf, sizeof(buf), "%d", st.rumble_haptic);
                if (slider_int("home_rumble_haptic", 896, 540, 768, "触覚パルスの強さ",
                        &st.rumble_haptic, 0, 100, buf)) {
                    write_rumble("rumble_haptic_strength.txt", st.rumble_haptic);
                }
                draw_text(896, 660, 18.0f, sub_col(fade),
                    "変更は再起動なしで反映されます（最大1秒）");
                draw_text(896, 694, 18.0f, sub_col(fade),
                    "振動設定は共通フォルダの rumble_*.txt に保存されます");
            } else if (st.screen == HomeScreen::Master) {
                {
                    float alpha_pct = pcfg.home_alpha * 100.0f;
                    char buf[32]{};
                    snprintf(buf, sizeof(buf), "%.0f%%", alpha_pct);
                    const bool done = slider_float("home_master_alpha", 896, 330, 768,
                        "ウィンドウの不透明度", &alpha_pct, 30.0f, 100.0f, "%.0f", buf);
                    pcfg.home_alpha = alpha_pct / 100.0f;
                    if (done) popup_cfg::save();
                }
                draw_text(896, 430, 20.0f, text_col(fade), "表示の切り替え");
                ImGui::PushFont(NULL, 20.0f * sx);
                ImGui::SetCursorPos(ImVec2(X(896), Y(470)));
                if (ImGui::Checkbox("FPSメーター##home_master_fps", &stats.show_fps)) {
                    allow_renderer_frame_processing(stats.show_fps);
                }
                ImGui::SetCursorPos(ImVec2(X(896), Y(518)));
                if (ImGui::Checkbox("フレームタイム##home_master_frametime", &stats.show_frametime)) {
                    allow_renderer_frame_processing(stats.show_frametime);
                }
                ImGui::SetCursorPos(ImVec2(X(896), Y(566)));
                if (ImGui::Checkbox("セッションタイム##home_master_playtime", &stats.show_playtime)) {
                    allow_renderer_frame_processing(stats.show_playtime);
                }
                ImGui::SetCursorPos(ImVec2(X(896), Y(614)));
                ImGui::Checkbox("通知履歴ウィンドウ##home_master_history", &show_notification_history);
                ImGui::PopFont();

                draw_text(896, 682, 20.0f, text_col(fade), "言語");
                ImGui::SetCursorPos(ImVec2(X(896), Y(718)));
                ImGui::PushItemWidth(X(368));
                ImGui::PushFont(NULL, 19.0f * sx);
                ImGui::ListBox("##home_master_language", &current_language, valid_languages,
                    (int)(sizeof(valid_languages) / sizeof(valid_languages[0])), 5);
                ImGui::PopFont();
                ImGui::PopItemWidth();
                // trophy rank icon set selector (applies immediately)
                draw_text_bold(1296, 682, 21.0f, text_col(fade), "トロフィー画像");
                {
                    static const char *icon_set_labels[] = {
                        "A リアル", "B ゲームアイコン", "C フラット", "D ファンタジー",
                        "E メダル", "F 六角バッヂ", "G ロゼット", "H 盾バッヂ",
                        "描画カップ"
                    };
                    ImGui::SetCursorPos(ImVec2(X(1296), Y(716)));
                    ImGui::PushItemWidth(X(368));
                    ImGui::PushFont(NULL, 20.0f * sx);
                    if (ImGui::Combo("##home_master_icon_set", &pcfg.trophy_icon_set,
                                     icon_set_labels, 9)) {
                        popup_cfg::trophy_icon_retry(pcfg.trophy_icon_set);
                        popup_cfg::save();
                    }
                    ImGui::PopFont();
                    ImGui::PopItemWidth();
                    // preview of the selected set (gold / silver / bronze)
                    draw_rank_icon(dl, 1328, 800, 56.0f, 2, fade, 0.9f);
                    draw_rank_icon(dl, 1408, 800, 56.0f, 1, fade, 0.9f);
                    draw_rank_icon(dl, 1488, 800, 56.0f, 0, fade, 0.9f);
                }
                ImGui::SetCursorPos(ImVec2(X(1296), Y(848)));
                ImGui::PushFont(NULL, 19.0f * sx);
                if (ImGui::Button("保存##home_master_save", ImVec2(X(160), Y(44)))) {
                    save_settings = true;
                }
                ImGui::PopFont();
                draw_text(1472, 860, 17.0f, sub_col(fade), "言語の変更は再起動後に反映されます");
            } else if (st.screen == HomeScreen::Other) {
                struct Entry { const char *label; const char *desc; int action; };
                static const Entry entries[] = {
                    {"ユーザー情報", "名前・Steam ID・プレイ時間", 0},
                    {"フレンド一覧", "チャット・招待", 1},
                    {"通知履歴", "最近の通知", 2},
                    {"スクリーンショット", "ギャラリーを開く", 3},
                    {"全体設定", "ユーザー名・言語", 4},
                    {"テスト実績", "テスト通知を表示", 5},
                    {"Steam IDをコピー", "クリップボードへコピー", 6},
                };
                for (int i = 0; i < 7; ++i) {
                    const float ey = 320.0f + i * 82.0f;
                    const bool hovered = mouse_in(896, ey, 768, 68);
                    dl->AddRectFilled(ImVec2(X(896), Y(ey)), ImVec2(X(1664), Y(ey + 68)),
                        hovered ? COL(70, 140, 240, (int)(110.0f * fade))
                                : COL(255, 255, 255, (int)(26.0f * fade)), 14.0f * sx);
                    dl->AddRect(ImVec2(X(896), Y(ey)), ImVec2(X(1664), Y(ey + 68)),
                                edge_col(fade), 14.0f * sx, 0, 1.0f);
                    draw_text_bold(932, ey + 10, 24.0f, text_col(fade), entries[i].label);
                    draw_text(932, ey + 40, 17.0f, sub_col(fade), entries[i].desc);
                    if (hovered && ImGui::IsMouseClicked(0)) {
                        switch (entries[i].action) {
                            case 0: show_user_info = !show_user_info; break;
                            case 1: st.show_friends_window = !st.show_friends_window; break;
                            case 2: show_notification_history = !show_notification_history; break;
                            case 3: show_screenshots_window = !show_screenshots_window; break;
                            case 4: show_settings = !show_settings; break;
                            case 5: show_test_achievement(); break;
                            case 6: {
                                auto friend_id_str = std::to_string(
                                    settings->get_local_steam_id().ConvertToUint64());
                                ImGui::SetClipboardText(friend_id_str.c_str());
                                break;
                            }
                        }
                    }
                }
            }
        }
        ImGui::PopStyleVar(); // alpha
    }
    ImGui::End();

    // ---------- legacy windows (opened from その他) ----------
    {
        uint32 style_color_stack = apply_global_style_color();

        if (show_user_info) {
            ImGui::SetNextWindowBgAlpha(1.0f);
            if (ImGui::Begin("ユーザー情報##legacy_user_info", &show_user_info,
                    ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse)) {
                ImGui::LabelText("##playinglabel", translationUserPlaying[current_language],
                    settings->get_local_name(),
                    settings->get_local_steam_id().ConvertToUint64(),
                    settings->get_local_game_id().AppID());
                if (settings->record_playtime && playtime_counter) {
                    uint64_t session_sec = playtime_counter->session_seconds();
                    uint64_t total_sec = playtime_counter->seconds();
                    char session_buf[32]{};
                    char total_buf[32]{};
                    snprintf(session_buf, sizeof(session_buf), "%02u:%02u:%02u",
                        (unsigned)(session_sec / 3600),
                        (unsigned)((session_sec / 60) % 60),
                        (unsigned)(session_sec % 60));
                    snprintf(total_buf, sizeof(total_buf), translationTotalTime[current_language],
                        (unsigned)(total_sec / 3600),
                        (unsigned)((total_sec % 3600) / 60));
                    ImGui::LabelText("##playtime", translationTotalTimeText[current_language],
                        total_buf, session_buf);
                }
            }
            ImGui::End();
        }

        if (st.show_friends_window) {
            ImGui::SetNextWindowBgAlpha(1.0f);
            if (ImGui::Begin(translationFriends[current_language], &st.show_friends_window,
                    ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse)) {
                if (friends.empty()) {
                    ImGui::TextDisabled("フレンドはいません");
                } else {
                    if (i_have_lobby) {
                        std::string inviteAll(translationInviteAll[current_language]);
                        inviteAll.append("##PopupInviteAllFriends");
                        if (ImGui::Button(inviteAll.c_str())) {
                            invite_all_friends_clicked = true;
                        }
                    }
                    if (ImGuiHelper_BeginListBox("##legacy_friends", static_cast<int>(friends.size()))) {
                        std::for_each(friends.begin(), friends.end(),
                            [this](std::pair<Friend const, friend_window_state> &i) {
                                ImGui::PushID(i.second.id - base_friend_window_id + base_friend_item_id);
                                ImGui::Selectable(i.second.window_title.c_str(), false,
                                                  ImGuiSelectableFlags_AllowDoubleClick);
                                build_friend_context_menu(i.first, i.second);
                                if (ImGui::IsItemClicked() && ImGui::IsMouseDoubleClicked(0)) {
                                    i.second.window_state |= window_state_show;
                                }
                                ImGui::PopID();
                                build_friend_window(i.first, i.second);
                            });
                        ImGui::EndListBox();
                    }
                }
            }
            ImGui::End();
        }

        if (show_notification_history) {
            ImGui::SetNextWindowBgAlpha(1.0f);
            ImGui::SetNextWindowSize(ImVec2(X(640), Y(480)), ImGuiCond_FirstUseEver);
            if (ImGui::Begin(translationHistory[current_language], &show_notification_history,
                    ImGuiWindowFlags_NoCollapse)) {
                if (ImGui::Button(translationClearAll[current_language])) {
                    notification_history.clear();
                    notification_history_cache.clear();
                    notification_history_cache_dirty = false;
                }
                ImGui::Separator();
                if (notification_history.empty()) {
                    ImGui::TextDisabled(translationNoNotification[current_language]);
                } else {
                    ImGui::BeginChild("##history_scroll");
                    if (notification_history_cache_dirty) {
                        notification_history_cache.clear();
                        notification_history_cache.reserve(notification_history.size());
                        for (auto it = notification_history.rbegin(); it != notification_history.rend(); ++it) {
                            const time_t total_sec = std::chrono::duration_cast<std::chrono::seconds>(it->timestamp).count();
                            struct tm local_tm_buf{};
#ifdef _MSC_VER
                            localtime_s(&local_tm_buf, &total_sec);
#else
                            localtime_r(&total_sec, &local_tm_buf);
#endif
                            const char *type_label = "?";
                            switch ((notification_type)it->type) {
                                case notification_type::message: type_label = translationHistoryChat[current_language]; break;
                                case notification_type::invite: type_label = translationHistoryInvite[current_language]; break;
                                case notification_type::achievement: type_label = translationHistoryAchievement[current_language]; break;
                                case notification_type::achievement_progress: type_label = translationHistoryProgress[current_language]; break;
                                case notification_type::auto_accept_invite: type_label = translationHistoryAutoInvite[current_language]; break;
                                case notification_type::screenshot: type_label = translationHistoryScreenshot[current_language]; break;
                            }
                            std::string display_msg = it->message;
                            if (it->type == static_cast<uint8>(notification_type::achievement) ||
                                it->type == static_cast<uint8>(notification_type::achievement_progress)) {
                                size_t pos = display_msg.find('\n');
                                if (pos != std::string::npos) {
                                    display_msg.replace(pos, 1, " — ");
                                }
                            }
                            std::string line = (std::ostringstream{}
                                << "[" << std::setw(2) << std::setfill('0') << local_tm_buf.tm_hour << ":"
                                << std::setw(2) << std::setfill('0') << local_tm_buf.tm_min << ":"
                                << std::setw(2) << std::setfill('0') << local_tm_buf.tm_sec << "] "
                                << type_label << "  "
                                << display_msg).str();
                            notification_history_cache.push_back(std::move(line));
                        }
                        notification_history_cache_dirty = false;
                    }
                    for (const auto &line : notification_history_cache) {
                        ImGui::TextWrapped("%s", line.c_str());
                        ImGui::Separator();
                    }
                    ImGui::EndChild();
                }
            }
            ImGui::End();
        }

        if (show_settings) {
            ImGui::SetNextWindowBgAlpha(1.0f);
            if (ImGui::Begin(translationGlobalSettingsWindow[current_language], &show_settings)) {
                ImGui::Text("%s", translationGlobalSettingsWindowDescription[current_language]);
                ImGui::Separator();
                ImGui::Text("%s", translationUsername[current_language]);
                ImGui::SameLine();
                ImGui::InputText("##username", username_text, sizeof(username_text), 0);
                ImGui::Separator();
                ImGui::Text("%s", translationLanguage[current_language]);
                ImGui::ListBox("##language", &current_language, valid_languages,
                    (int)(sizeof(valid_languages) / sizeof(valid_languages[0])), 7);
                ImGui::Text(translationSelectedLanguage[current_language], valid_languages[current_language]);
                ImGui::Separator();
                ImGui::Text("%s", translationRestartTheGameToApply[current_language]);
                if (ImGui::Button(translationSave[current_language])) {
                    save_settings = true;
                    show_settings = false;
                }
            }
            ImGui::End();
        }

        if (show_url.size()) {
            std::string url = show_url;
            bool show = true;
            ImGui::SetNextWindowBgAlpha(1.0f);
            if (ImGui::Begin(URL_WINDOW_NAME, &show)) {
                ImGui::Text("%s", translationSteamOverlayURL[current_language]);
                ImGui::Spacing();
                ImGui::PushItemWidth(ImGui::CalcTextSize(url.c_str()).x + 20);
                ImGui::InputText("##url_copy", (char *)url.data(), url.size(), ImGuiInputTextFlags_ReadOnly);
                ImGui::PopItemWidth();
                ImGui::Spacing();
                if (ImGui::Button(translationClose[current_language]) || !show)
                    show_url = "";
            }
            ImGui::End();
        }

        bool show_warning = warn_local_save || warn_bad_appid;
        if (show_warning) {
            ImGui::SetNextWindowSizeConstraints(ImVec2(ImGui::GetFontSize() * 32, ImGui::GetFontSize() * 32), ImVec2(8192, 8192));
            ImGui::SetNextWindowFocus();
            ImGui::SetNextWindowBgAlpha(1.0f);
            if (ImGui::Begin(translationWarning[current_language], &show_warning)) {
                if (warn_bad_appid) {
                    ImGui::TextColored(ImVec4(255, 0, 0, 255), "%s %s %s",
                        translationWarning[current_language], translationWarning[current_language], translationWarning[current_language]);
                    ImGui::TextWrapped("%s", translationWarningDescription_badAppid[current_language]);
                    ImGui::TextColored(ImVec4(255, 0, 0, 255), "%s %s %s",
                        translationWarning[current_language], translationWarning[current_language], translationWarning[current_language]);
                }
                if (warn_local_save) {
                    ImGui::TextColored(ImVec4(255, 0, 0, 255), "%s %s %s",
                        translationWarning[current_language], translationWarning[current_language], translationWarning[current_language]);
                    ImGui::TextWrapped("%s", translationWarningDescription_localSave[current_language]);
                    ImGui::TextColored(ImVec4(255, 0, 0, 255), "%s %s %s",
                        translationWarning[current_language], translationWarning[current_language], translationWarning[current_language]);
                }
            }
            ImGui::End();
            if (!show_warning) {
                warn_local_save = false;
                warn_bad_appid = false;
            }
        }

        if (style_color_stack) ImGui::PopStyleColor((int)style_color_stack);
    }

    ImGui::PopStyleColor(19);
    ImGui::PopStyleVar(2);
    ImGui::PopFont();
}


void Steam_Overlay::load_next_ach_icon()
{
    // this function only works when icons pagination is active, request-based loading is not supported too (pagination=0)
    if (!settings->overlay_upload_achs_icons_to_gpu || settings->paginated_achievements_icons <= 0 || achievements.empty()) return;

    size_t linear_idx = last_loaded_ach_icon / 2; // 2 icons per achievement, 1 achieved, 1 unachieved
    if (linear_idx >= achievements.size()) {
        last_loaded_ach_icon = 0;
        linear_idx = 0;
    }

#ifndef EMU_RELEASE_BUILD
    auto now1 = std::chrono::high_resolution_clock::now();
#endif

    auto &ach = achievements.at(linear_idx);
    ++last_loaded_ach_icon;

    bool achieved = last_loaded_ach_icon % 2 != 0;
    auto &icon_rsrc = achieved ? ach.icon : ach.icon_gray;
    // always force upload to GPU in background-loading mode (pagination > 0)
    bool loaded = try_load_ach_icon(ach, achieved, true);

#ifndef EMU_RELEASE_BUILD
    if (loaded) {
        auto now2 = std::chrono::high_resolution_clock::now();
        auto dd = (unsigned)std::chrono::duration_cast<std::chrono::milliseconds>(now2 - now1).count();
        PRINT_DEBUG("uploaded an achievement icon to GPU in %u ms", dd);
    }
#endif

}

void Steam_Overlay::SetupOverlay()
{
    if (settings->disable_overlay) return;

    PRINT_DEBUG_ENTRY();
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);

    bool not_called_yet = false;
    if (setup_overlay_called.compare_exchange_weak(not_called_yet, true)) {
        if (settings->overlay_hook_delay_sec > 0) {
            PRINT_DEBUG("waiting %i seconds", settings->overlay_hook_delay_sec);
            renderer_detector_delay_thread.start();
        } else {
            // "HITMAN 3" fails if the detector was started later (after a delay)
            // so request the renderer detector immediately (the old behavior)
            request_renderer_detector();
            renderer_hook_init_thread.start();
        }
    }
}

void Steam_Overlay::UnSetupOverlay()
{
    if (settings->disable_overlay) return;

    PRINT_DEBUG_ENTRY();
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);

    bool already_called = true;
    if (setup_overlay_called.compare_exchange_weak(already_called, false)) {
        is_ready = false;

        renderer_hook_init_thread.kill();
        renderer_detector_delay_thread.kill();

        // stop internal frame processing & restore cursor
        if (_renderer) {
            // for some reason this gets triggered after the overlay instance has been destroyed
            // I assume because the game de-initializes DX later after closing Steam APIs
            // this hacky solution just sets it to an empty function
            _renderer->OverlayHookReady = [](InGameOverlay::OverlayHookState){};
            _renderer->OverlayProc = [](){};

            allow_renderer_frame_processing(false, true);
            obscure_game_input(false);

            PRINT_DEBUG("releasing any images resources");
            for (auto &ach : achievements) {
                if (ach.icon->GetResourceId() != 0) {
                    ach.icon->Unload();
                }

                if (ach.icon_gray->GetResourceId() != 0) {
                    ach.icon_gray->Unload();
                }
            }

            // Unload screenshot textures
            for (auto &item : screenshot_items) {
                if (item.texture) {
                    if (item.texture->GetResourceId() != 0)
                        item.texture->Unload();
                    item.texture->Delete();
                }
            }
            screenshot_items.clear();
            preview_pixels.clear();
            preview_pixels_w = 0;
            preview_pixels_h = 0;
            if (preview_texture) {
                if (preview_texture->GetResourceId() != 0)
                    preview_texture->Unload();
                preview_texture->Delete();
                preview_texture = nullptr;
            }
            unpin_all_screenshots();

            // manually calling this dtor looks bad, but it actually prevents a lot of crashes on exit, don't remove it!
            // many DX12 games will crash on exit if the hook wasn't manually removed (ex appid 2933080, 1583230)
            _renderer->~RendererHook_t();
            _renderer = nullptr;
        }

        cleanup_renderer_hook();
    }

    PRINT_DEBUG("done *********");
}

bool Steam_Overlay::Ready() const
{
    return !settings->disable_overlay && is_ready && late_init_imgui;
}

bool Steam_Overlay::NeedPresent() const
{
    PRINT_DEBUG_ENTRY();
    return !settings->disable_overlay;
}

void Steam_Overlay::SetNotificationPosition(ENotificationPosition eNotificationPosition)
{
    if (settings->disable_overlay) return;

    PRINT_DEBUG("TODO %i", (int)eNotificationPosition);
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);

    notif_position = eNotificationPosition;
}

void Steam_Overlay::SetNotificationInset(int nHorizontalInset, int nVerticalInset)
{
    if (settings->disable_overlay) return;

    PRINT_DEBUG("TODO x=%i y=%i", nHorizontalInset, nVerticalInset);
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);

    h_inset = nHorizontalInset;
    v_inset = nVerticalInset;
}

void Steam_Overlay::OpenOverlayInvite(CSteamID lobbyId)
{
    PRINT_DEBUG("%llu", lobbyId.ConvertToUint64());
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);
    if (!Ready()) return;

    // remember the lobby the game wants the invitations to be sent to,
    // the actual invite happens later when the user clicks "invite" on a friend
    if (lobbyId.IsValid()) {
        invite_lobby_id = lobbyId.ConvertToUint64();
    }
    ShowOverlay(true);
}

void Steam_Overlay::OpenOverlay(const char* pchDialog)
{
    PRINT_DEBUG("TODO '%s'", pchDialog);
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);
    if (!Ready()) return;

    // TODO: Show pages depending on pchDialog
    if ((strncmp(pchDialog, "Friends", sizeof("Friends") - 1) == 0) && (settings->overlayAutoAcceptInvitesCount() > 0)) {
        PRINT_DEBUG("won't open overlay's friends list because some friends are defined in the auto accept list");
        add_auto_accept_invite_notification();
    } else {
        ShowOverlay(true);
    }
}

void Steam_Overlay::OpenOverlayWebpage(const char* pchURL)
{
    PRINT_DEBUG("TODO '%s'", pchURL);
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);
    if (!Ready()) return;

    show_url = pchURL;
    ShowOverlay(true);
}

bool Steam_Overlay::ShowOverlay() const
{
    return show_overlay;
}

void Steam_Overlay::ShowOverlay(bool state)
{
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);
    if (!Ready() || show_overlay == state) return;

    show_overlay = state;
    overlay_state_changed = true;
    if (state) home_ui_reset_pending = true;

    PRINT_DEBUG("%i", (int)state);

    Steam_Overlay::allow_renderer_frame_processing(state);
    Steam_Overlay::obscure_game_input(state);

}

void Steam_Overlay::SetLobbyInvite(Friend friendId, uint64 lobbyId)
{
    PRINT_DEBUG("%" PRIu64 " %llu", friendId.id(), lobbyId);
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);
    if (!Ready()) return;

    auto i = friends.find(friendId);
    if (i != friends.end())
    {
        auto& frd = i->second;
        frd.lobbyId = lobbyId;
        frd.window_state |= window_state_lobby_invite;
        // Make sure don't have rich presence invite and a lobby invite (it should not happen but who knows)
        frd.window_state &= ~window_state_rich_invite;
        add_invite_notification(*i);
        notify_sound_user_invite(i->second);
    }
}

void Steam_Overlay::SetRichInvite(Friend friendId, const char* connect_str)
{
    PRINT_DEBUG("%" PRIu64 " '%s'", friendId.id(), connect_str);
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);
    if (!Ready()) return;

    auto i = friends.find(friendId);
    if (i != friends.end())
    {
        auto& frd = i->second;
        strncpy(frd.connect, connect_str, k_cchMaxRichPresenceValueLength - 1);
        frd.window_state |= window_state_rich_invite;
        // Make sure don't have rich presence invite and a lobby invite (it should not happen but who knows)
        frd.window_state &= ~window_state_lobby_invite;
        add_invite_notification(*i);
        notify_sound_user_invite(i->second);
    }
}

void Steam_Overlay::FriendConnect(Friend _friend)
{
    if (settings->disable_overlay) return;

    PRINT_DEBUG("%" PRIu64 "", _friend.id());
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);

    // players connections might happen earlier before the overlay is ready
    // we don't want to miss them
    //if (!Ready()) return;

    int id = find_free_friend_id(friends);
    if (id != 0) {
        auto& item = friends[_friend];
        item.window_title = std::move(_friend.name() + " " + translationPlaying[current_language] + " " + std::to_string(_friend.appid()));
        item.window_state = window_state_none;
        item.id = id;
        memset(item.chat_input, 0, max_chat_len);
        item.joinable = false;
    } else {
        PRINT_DEBUG("error no free id to create a friend window");
    }
}

void Steam_Overlay::FriendDisconnect(Friend _friend)
{
    if (settings->disable_overlay) return;

    PRINT_DEBUG("%" PRIu64 "", _friend.id());
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);

    // players connections might happen earlier before the overlay is ready
    // we don't want to miss them
    //if (!Ready()) return;

    auto it = friends.find(_friend);
    if (it != friends.end())
        friends.erase(it);
}

// show a notification when the user unlocks an achievement
void Steam_Overlay::AddAchievementNotification(const std::string &ach_name, nlohmann::json const &ach, bool for_progress)
{
    if (settings->disable_overlay) return;

    PRINT_DEBUG("'%s' %i", ach_name.c_str(), (int)for_progress);
    std::lock_guard<std::recursive_mutex> lock(overlay_mutex);

    // Phase 1: Update achievement data regardless of Ready() state.
    // This keeps the achievement list accurate even if the overlay isn't
    // fully initialized yet (e.g., during the startup window before late_init_imgui).
    for (auto &a : achievements) {
        if (a.name == ach_name) {
            try {
                // lock to prevent modifications to this json object
                std::lock_guard<std::recursive_mutex> lock2(global_mutex);

                a.achieved = ach.value("earned", false);
                a.unlock_time = ach.value("earned_time", static_cast<uint32>(0));
                a.progress = ach.value("progress", static_cast<uint32>(0));
                a.max_progress = ach.value("max_progress", static_cast<uint32>(0));
            } catch(...) {}

            // Phase 2: Only show notification if overlay is ready
            if (!Ready()) return;

            if (a.achieved && !for_progress) { // here we don't show the progress indications
                post_achievement_notification(a, for_progress);
                // sound is now played when notification is actually shown (delayed with queue)
            } else if (for_progress && !settings->disable_overlay_achievement_progress) { // progress indication is shown for locked achievements only
                // post notification if this isn't a progress, or a progress and the user didn't disable these notifications
                post_achievement_notification(a, for_progress);
                // don't play sound
            }
            break;
        }
    }
}



// -- steam run callbacks --
void Steam_Overlay::steam_run_callback_update_my_lobby()
{
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    Steam_Friends* steamFriends = get_steam_client()->steam_friends;
    if (std::string(steamFriends->get_friend_rich_presence_silent(settings->get_local_steam_id(), "connect")).length() > 0) {
        i_have_lobby = true;
    } else if (settings->get_lobby().IsValid()) {
        i_have_lobby = true;
    } else {
        i_have_lobby = false;
    }
}

bool Steam_Overlay::is_friend_joinable(std::pair<const Friend, friend_window_state> &f)
{
    PRINT_DEBUG("%" PRIu64 "", f.first.id());
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    Steam_Friends* steamFriends = get_steam_client()->steam_friends;

    if (std::string(steamFriends->get_friend_rich_presence_silent((uint64)f.first.id(), "connect")).length() > 0 ) {
        PRINT_DEBUG("%" PRIu64 " true (connect string)", f.first.id());
        return true;
    }

    FriendGameInfo_t friend_game_info{};
    steamFriends->GetFriendGamePlayed((uint64)f.first.id(), &friend_game_info);
    if (friend_game_info.m_steamIDLobby.IsValid() && (f.second.window_state & window_state_lobby_invite)) {
        PRINT_DEBUG("%" PRIu64 " true (friend in a game)", f.first.id());
        return true;
    }

    PRINT_DEBUG("%" PRIu64 " false", f.first.id());
    return false;
}

void Steam_Overlay::invite_friend(uint64 friend_id, class Steam_Friends* steamFriends, class Steam_Matchmaking* steamMatchmaking)
{
    std::string connect_str = steamFriends->get_friend_rich_presence_silent(settings->get_local_steam_id(), "connect");
    if (connect_str.length() > 0) {
        steamFriends->InviteUserToGame(friend_id, connect_str.c_str());
        PRINT_DEBUG("sent game invitation to friend with id = %llu", friend_id);
    } else {
        // prefer the lobby the game explicitly passed to OpenOverlayInvite(),
        // otherwise fall back to the last joined lobby
        CSteamID lobby_id( invite_lobby_id.load(std::memory_order_relaxed) );
        if (!lobby_id.IsValid()) {
            lobby_id = settings->get_lobby();
        }

        if (lobby_id.IsValid()) {
            steamMatchmaking->InviteUserToLobby(lobby_id, friend_id);
            PRINT_DEBUG("sent lobby invitation (%llu) to friend with id = %llu", lobby_id.ConvertToUint64(), friend_id);
        }
    }
}

void Steam_Overlay::steam_run_callback_friends_actions()
{
    Steam_Friends* steamFriends = get_steam_client()->steam_friends;
    Steam_Matchmaking* steamMatchmaking = get_steam_client()->steam_matchmaking;

    std::for_each(friends.begin(), friends.end(), [this](std::pair<Friend const, friend_window_state> &i) {
        i.second.joinable = is_friend_joinable(i);
    });

    while (!has_friend_action.empty()) {
        auto friend_info = friends.find(has_friend_action.front());
        if (friend_info != friends.end()) {
            uint64 friend_id = (uint64)friend_info->first.id();
            // The user clicked on "Send"
            if (friend_info->second.window_state & window_state_send_message) {
                char* input = friend_info->second.chat_input;
                char* end_input = input + strlen(input);
                char* printable_char = std::find_if(input, end_input, [](char c) { return std::isgraph(c); });

                // Check if the message contains something else than blanks
                if (printable_char != end_input) {
                    // Handle chat send
                    Common_Message msg;
                    Steam_Messages* steam_messages = new Steam_Messages;
                    steam_messages->set_type(Steam_Messages::FRIEND_CHAT);
                    steam_messages->set_message(friend_info->second.chat_input);
                    msg.set_allocated_steam_messages(steam_messages);
                    msg.set_source_id(settings->get_local_steam_id().ConvertToUint64());
                    msg.set_dest_id(friend_id);
                    network->sendTo(&msg, true);

                    friend_info->second.chat_history.append(get_steam_client()->settings_client->get_local_name()).append(": ").append(input).append("\n", 1);
                }
                *input = 0; // Reset the input field

                friend_info->second.window_state &= ~window_state_send_message;
            }
            // The user clicked on "Invite" (but invite all wasn't clicked)
            if (friend_info->second.window_state & window_state_invite) {
                invite_friend(friend_id, steamFriends, steamMatchmaking);

                friend_info->second.window_state &= ~window_state_invite;
            }
            // The user clicked on "Join"
            if (friend_info->second.window_state & window_state_join) {
                std::string connect = steamFriends->get_friend_rich_presence_silent(friend_id, "connect");
                // The user got a lobby invite and accepted it
                if (friend_info->second.window_state & window_state_lobby_invite) {
                    GameLobbyJoinRequested_t data;
                    data.m_steamIDLobby.SetFromUint64(friend_info->second.lobbyId);
                    data.m_steamIDFriend.SetFromUint64(friend_id);
                    callbacks->addCBResult(data.k_iCallback, &data, sizeof(data));

                    friend_info->second.window_state &= ~window_state_lobby_invite;
                } else {
                    // The user got a rich presence invite and accepted it
                    if (friend_info->second.window_state & window_state_rich_invite) {
                        GameRichPresenceJoinRequested_t data = {};
                        data.m_steamIDFriend.SetFromUint64(friend_id);
                        strncpy(data.m_rgchConnect, friend_info->second.connect, k_cchMaxRichPresenceValueLength - 1);
                        callbacks->addCBResult(data.k_iCallback, &data, sizeof(data));

                        friend_info->second.window_state &= ~window_state_rich_invite;
                    } else if (connect.length() > 0) {
                        GameRichPresenceJoinRequested_t data = {};
                        data.m_steamIDFriend.SetFromUint64(friend_id);
                        strncpy(data.m_rgchConnect, connect.c_str(), k_cchMaxRichPresenceValueLength - 1);
                        callbacks->addCBResult(data.k_iCallback, &data, sizeof(data));
                    }

                    //Not sure about this but it fixes sonic racing transformed invites
                    FriendGameInfo_t friend_game_info = {};
                    steamFriends->GetFriendGamePlayed(friend_id, &friend_game_info);
                    uint64 lobby_id = friend_game_info.m_steamIDLobby.ConvertToUint64();
                    if (lobby_id) {
                        GameLobbyJoinRequested_t data;
                        data.m_steamIDLobby.SetFromUint64(lobby_id);
                        data.m_steamIDFriend.SetFromUint64(friend_id);
                        callbacks->addCBResult(data.k_iCallback, &data, sizeof(data));
                    }
                }

                friend_info->second.window_state &= ~window_state_join;
            }
        }
        has_friend_action.pop();
    }

}

void Steam_Overlay::steam_run_callback()
{
    if (!Ready()) return;

    if (overlay_state_changed) {
        overlay_state_changed = false;

        GameOverlayActivated_t data{};
        data.m_bActive = show_overlay;
        data.m_bUserInitiated = true;
        data.m_dwOverlayPID = 123;
        data.m_nAppID = settings->get_local_game_id().AppID();
        callbacks->addCBResult(data.k_iCallback, &data, sizeof(data));
    }

    Steam_Friends* steamFriends = get_steam_client()->steam_friends;
    Steam_Matchmaking* steamMatchmaking = get_steam_client()->steam_matchmaking;

    if (save_settings) {
        save_settings = false;

        const char *language_text = valid_languages[current_language];
        save_global_settings(get_steam_client()->local_storage, username_text, language_text);
        get_steam_client()->settings_client->set_local_name(username_text);
        get_steam_client()->settings_server->set_local_name(username_text);
        get_steam_client()->settings_client->set_language(language_text);
        get_steam_client()->settings_server->set_language(language_text);
        steamFriends->resend_friend_data();
    }

    steam_run_callback_update_my_lobby();

    // if variable == true, then set it to false and return true (because state was changed) in that case
    bool yes_clicked = true;
    if (invite_all_friends_clicked.compare_exchange_weak(yes_clicked, false)) {
        PRINT_DEBUG("Steam_Overlay will send invitations to [%zu] friends if they're using the same app", friends.size());
        uint32 current_appid = settings->get_local_game_id().AppID();
        for (auto &fr : friends) {
            if (fr.first.appid() == current_appid) { // friend is playing the same game
                uint64 friend_id = (uint64)fr.first.id();
                invite_friend(friend_id, steamFriends, steamMatchmaking);
            }
        }
    }

    // don't wait to lock the overlay mutex
    // * the overlay proc might be active and holding the overlay mutex
    // * this steam callback will be blocked, but it has the global mutex locked
    // * the overlay proc tries to lock the global mutex, but since we have it, it will be blocked forever
    if (overlay_mutex.try_lock()) {
        if (Ready()) {
            // ==============================================================
            // call steam callbacks that has to change the overlay state here
            // ==============================================================

            steam_run_callback_friends_actions();
        }

        overlay_mutex.unlock();
    }
}



// -- steam networking callbacks --
void Steam_Overlay::networking_msg_received(Common_Message *msg)
{
    if (msg->has_steam_messages()) {
        std::lock_guard<std::recursive_mutex> lock(overlay_mutex);

        Friend frd;
        frd.set_id(msg->source_id());
        auto friend_info = friends.find(frd);
        if (friend_info != friends.end()) {
            Steam_Messages const& steam_message = msg->steam_messages();
            // Change color to cyan for friend
            friend_info->second.chat_history.append(friend_info->first.name() + ": " + steam_message.message()).append("\n", 1);
            if (!(friend_info->second.window_state & window_state_show)) {
                friend_info->second.window_state |= window_state_need_attention;
            }

            add_chat_message_notification(friend_info->first.name() + ": " + steam_message.message());
            notify_sound_user_invite(friend_info->second);
        }
    }
}

// -- Screenshot capture callback --
void Steam_Overlay::on_screenshot_captured(const InGameOverlay::ScreenshotCallbackParameter_t* screenshot, void* userParameter)
{
    auto* self = static_cast<Steam_Overlay*>(userParameter);
    if (!screenshot || !screenshot->Data || screenshot->Width == 0 || screenshot->Height == 0)
        return;

    auto pixels = ScreenshotFormat::ConvertToRGBA(screenshot, 4);
    if (pixels.empty())
        return;

    CapturedScreenshot item;
    item.width = screenshot->Width;
    item.height = screenshot->Height;
    item.pixels_rgb = std::move(pixels);

    std::lock_guard<std::mutex> lock(self->captured_screenshots_mutex);
    self->captured_screenshots_queue.push_back(std::move(item));
}

void Steam_Overlay::process_captured_screenshots()
{
    std::vector<CapturedScreenshot> batch;
    {
        std::lock_guard<std::mutex> lock(captured_screenshots_mutex);
        if (captured_screenshots_queue.empty()) return;
        batch.swap(captured_screenshots_queue);
    }

    for (auto& item : batch) {
        char buff[128];
        auto now = std::chrono::system_clock::now();
        auto now_time = std::chrono::system_clock::to_time_t(now);
        struct tm local_tm{};
#ifdef _MSC_VER
        localtime_s(&local_tm, &now_time);
#else
        localtime_r(&now_time, &local_tm);
#endif
        size_t written = std::strftime(buff, sizeof(buff), settings->overlay_appearance.screenshot_datetime_format.c_str(), &local_tm);
        if (!written) {
            std::strftime(buff, sizeof(buff), "%Y/%m/%d - %H:%M:%S", &local_tm);
        }
        std::string filename = buff;
        for (char& c : filename) {
            if (c == ':' || c == '/' || c == '\\' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
                c = '.';
            }
        }
        filename += ".png";

        if (local_storage->save_screenshot(filename, item.pixels_rgb.data(), item.width, item.height, 4)) {
            PRINT_DEBUG("Screenshot saved: %s", filename.c_str());
            submit_notification(notification_type::screenshot, translationScreenshotSaved[current_language] + filename);
        } else {
            PRINT_DEBUG("Failed to save screenshot!");
        }
    }

    refresh_screenshots_list();
}

// -- Screenshots directory scanning --
void Steam_Overlay::refresh_screenshots_list()
{
    // Unload existing textures
    for (auto& item : screenshot_items) {
        if (item.texture) {
            if (item.texture->GetResourceId() != 0)
                item.texture->Unload();
            item.texture->Delete();
        }
    }
    screenshot_items.clear();

    if (!local_storage->dir_exists(Local_Storage::screenshots_folder)) {
        return;
    }

    std::string path = local_storage->get_path(Local_Storage::screenshots_folder);
    auto filenames = Local_Storage::get_filenames_path(path);

    for (auto& f : filenames) {
        if (f.size() < 4) continue;
        std::string ext = f.substr(f.size() - 4);
        if (ext != ".png" && ext != ".PNG") continue;

        ScreenshotItem item;
        item.filename = f;
        item.full_path = path + PATH_SEPARATOR + f;
        // Read file modification time
#ifdef __WINDOWS__
        struct _stat st;
        auto wstat_path = common_helpers::to_wstr(item.full_path);
        if (_wstat(wstat_path.c_str(), &st) == 0)
            item.mtime = st.st_mtime;
#else
        struct stat st;
        if (stat(item.full_path.c_str(), &st) == 0)
            item.mtime = st.st_mtime;
#endif
        if (_renderer)
            item.texture = _renderer->CreateResource();
        screenshot_items.push_back(std::move(item));
    }

    // Sort oldest first so the gallery shows screenshots in chronological order
    std::sort(screenshot_items.begin(), screenshot_items.end(),
              [](const ScreenshotItem& a, const ScreenshotItem& b) {
                  return a.mtime < b.mtime;
              });

    screenshots_loaded = true;
}

// -- Preview popup state cleanup --
// Releases the preview's GPU texture and resets all state flags. Callers are responsible
// for calling ImGui::CloseCurrentPopup() (or doing so in the same scope) if the popup is
// currently open — this helper only tears down the C++ state.
void Steam_Overlay::clear_preview_state()
{
    preview_screenshot_path.clear();
    preview_open_active = false;
    preview_delete_pending = false;
    preview_crop_mode = false;
    preview_crop_rect = ImVec4(0, 0, 0, 0);
    preview_crop_rect_prev = ImVec4(0, 0, 0, 0);
    preview_crop_drag = CropDragState{};
    preview_index = -1;
    if (preview_texture) {
        if (preview_texture->GetResourceId() != 0)
            preview_texture->Unload();
        preview_texture->Delete();
        preview_texture = nullptr;
    }
    preview_pixels.clear();
    preview_pixels_w = 0;
    preview_pixels_h = 0;
}

// -- Gallery window --
void Steam_Overlay::render_gallery_window()
{
    if (!show_screenshots_window) return;

    ImGui::PushFont(font_default);
    uint32 style_color_stack = apply_global_style_color();

    ImGui::SetNextWindowSizeConstraints(ImVec2(400, 300), ImVec2(8192, 8192));
    ImGui::SetNextWindowSize(ImVec2(700, 500), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowBgAlpha(1.0f);
    if (ImGui::Begin(translationScreenshots[current_language], &show_screenshots_window)) {
        // Delete/Unpin toolbar
        bool has_selection = false;
        for (auto& item : screenshot_items) {
            if (item.selected) { has_selection = true; break; }
        }

        if (!pinned_screenshots.empty()) {
            if (ImGui::Button(translationUnpinAll[current_language])) {
                unpin_all_screenshots();
            }
            ImGui::SameLine();
        }

        if (has_selection) {
            if (ImGui::Button(translationDeleteSelected[current_language])) {
                delete_all_selected = true;
                show_delete_confirmation = true;
                delete_confirm_open_active = true;
            }
            ImGui::SameLine();
        }

        if (!screenshot_items.empty()) {
            if (ImGui::Button(translationOpenFolder[current_language])) {
                std::string path = local_storage->get_path(Local_Storage::screenshots_folder);
#ifdef __WINDOWS__
                auto wpath = common_helpers::to_wstr(path);
                ShellExecuteW(NULL, L"open", wpath.c_str(), NULL, NULL, SW_SHOWNORMAL);
#elif defined(__linux__)
                std::string cmd = "xdg-open \"" + path + "\"";
                std::system(cmd.c_str());
#elif defined(__APPLE__)
                std::string cmd = "open \"" + path + "\"";
                std::system(cmd.c_str());
#endif
            }
        }

        ImGui::Separator();

        if (screenshot_items.empty()) {
            if (!screenshots_loaded)
                refresh_screenshots_list();
            if (screenshot_items.empty()) {
                ImGui::TextDisabled(translationNoScreenshotsYet[current_language]);
            }
        }

        // Thumbnail grid — use a fixed-column-count table so items don't
        // slide around when the window is resized.  Each column is sized
        // to exactly one thumbnail + checkbox + small gap.
        if (!screenshot_items.empty()) {
            const float thumb_width  = 160.0f;
            const float thumb_height = 90.0f;
            const float check_w = ImGui::GetFrameHeight()
                                  + ImGui::GetStyle().FramePadding.x * 2.0f;
            const float cell_w = thumb_width + check_w
                                 + ImGui::GetStyle().ItemSpacing.x;

            float avail_x = ImGui::GetContentRegionAvail().x;
            int columns = std::max(1, (int)(avail_x / cell_w));

            if (ImGui::BeginTable("##screenshot_grid", columns,
                    ImGuiTableFlags_SizingFixedFit)) {
                // Each column gets the same fixed width so the grid doesn't
                // reflow on tiny width changes.
                for (int c = 0; c < columns; ++c) {
                    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, cell_w);
                }
                for (int idx = 0; idx < (int)screenshot_items.size(); ++idx) {
                    ImGui::TableNextColumn();

                    auto& item = screenshot_items[idx];
                    ImGui::PushID(item.filename.c_str());

                // Load thumbnail texture lazily
                if (item.texture && item.texture->GetResourceId() == 0 && !item.failed_to_load) {
                    int img_w = 0, img_h = 0;
                    unsigned char* img = stbi_load(item.full_path.c_str(), &img_w, &img_h, nullptr, 4);
                    if (img) {
                        item.thumbnail_pixels.assign((size_t)thumb_width * (size_t)thumb_height * 4, 0);
                        stbir_resize_uint8_linear(img, img_w, img_h, 0,
                            item.thumbnail_pixels.data(), (int)thumb_width, (int)thumb_height, 0, STBIR_RGBA);
                        item.texture->AttachResource(item.thumbnail_pixels.data(), (uint32_t)thumb_width, (uint32_t)thumb_height);
                        stbi_image_free(img);
                    } else {
                        item.failed_to_load = true;
                    }
                }

                // Thumbnail image button
                if (item.texture && item.texture->GetResourceId() != 0) {
                    if (ImGui::ImageButton("##thumb", item.texture->GetResourceId(), ImVec2(thumb_width, thumb_height))) {
                        preview_index = idx;
                        preview_screenshot_path = item.full_path;
                    }
                } else {
                    ImGui::InvisibleButton("##thumb_placeholder", ImVec2(thumb_width, thumb_height));
                }

                // Right-click context menu
                if (ImGui::BeginPopupContextItem("##screenshot_ctx")) {
                    if (ImGui::Selectable(translationPin[current_language])) {
                        PinnedScreenshot pin;
                        pin.id = next_pin_id++;
                        pin.path = item.full_path;

                        int img_w = 0, img_h = 0;
                        unsigned char* img = stbi_load(item.full_path.c_str(), &img_w, &img_h, nullptr, 4);
                        if (img) {
                            pin.pixels.assign(img, img + ((size_t)img_w * (size_t)img_h * 4));
                            pin.pixels_w = (uint32_t)img_w;
                            pin.pixels_h = (uint32_t)img_h;
                            pin.size = ImVec2((float)img_w, (float)img_h);
                            if (pin.size.x > kContextPinMaxDim || pin.size.y > kContextPinMaxDim) {
                                float scale = std::min(kContextPinMaxDim / pin.size.x,
                                                       kContextPinMaxDim / pin.size.y);
                                pin.size.x *= scale;
                                pin.size.y *= scale;
                            }
                            if (_renderer) {
                                pin.texture = _renderer->CreateResource();
                                pin.texture->AttachResource(pin.pixels.data(), pin.pixels_w, pin.pixels_h);
                            }
                            stbi_image_free(img);
                        }
                        pin.focus_requested = true;
                        pinned_screenshots.push_back(std::move(pin));
                    }
                    if (ImGui::Selectable(translationDelete[current_language])) {
                        single_delete_path = item.full_path;
                        delete_all_selected = false;
                        show_delete_confirmation = true;
                        delete_confirm_open_active = true;
                    }
                    ImGui::EndPopup();
                }

                // Checkbox with text beside it, width limited to thumbnail width
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2, 2));
                ImGui::Checkbox("##sel", &item.selected);
                ImGui::PopStyleVar();
                ImGui::SameLine(0, 0);
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + thumb_width);
                // Show filename (without .png extension) below thumbnail
                {
                    std::string label = item.filename;
                    if (label.size() > 4)
                        label.resize(label.size() - 4);
                    ImGui::TextUnformatted(label.c_str());
                }
                ImGui::PopTextWrapPos();

                ImGui::PopID();
            }
            ImGui::EndTable();
            }
        }

        // -- Preview popup --
        if (!preview_screenshot_path.empty() || preview_open_active) {
            // Open the popup on the first frame only (not while navigating via Prev/Next)
            if (!preview_screenshot_path.empty() && !preview_open_active) {
                ImGui::OpenPopup(translationScreenshotPreview[current_language]);
                preview_open_active = true;

                // Find the index for Prev/Next navigation
                if (preview_index < 0 || preview_index >= (int)screenshot_items.size() ||
                    screenshot_items[preview_index].full_path != preview_screenshot_path)
                {
                    preview_index = -1;
                    for (int i = 0; i < (int)screenshot_items.size(); ++i) {
                        if (screenshot_items[i].full_path == preview_screenshot_path) {
                            preview_index = i;
                            break;
                        }
                    }
                }
                // Set initial window size proportional to display
                ImVec2 disp = ImGui::GetIO().DisplaySize;
                ImGui::SetNextWindowSize(ImVec2(disp.x * 0.8f, disp.y * 0.8f), ImGuiCond_Appearing);
            }
            // Removed AlwaysAutoResize so the user can resize the preview window.
            // Center the popup on screen so it never appears at a weird position.
            ImVec2 disp_center = ImGui::GetIO().DisplaySize;
            ImGui::SetNextWindowPos(ImVec2(disp_center.x * 0.5f, disp_center.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            ImGuiWindowFlags preview_flags = ImGuiWindowFlags_NoScrollbar;
            if (preview_crop_mode) {
                preview_flags |= ImGuiWindowFlags_NoMove;
            }
            bool preview_modal_open = true;
            if (ImGui::BeginPopupModal(translationScreenshotPreview[current_language], &preview_modal_open, preview_flags)) {
                // Navigate to a different screenshot
                // (path changed via Prev/Next → unload current texture so it reloads next frame)
                if (preview_texture && preview_index >= 0 && preview_index < (int)screenshot_items.size() &&
                    screenshot_items[preview_index].full_path != preview_screenshot_path)
                {
                    preview_screenshot_path = screenshot_items[preview_index].full_path;
                    // Reset crop state — old selection no longer applies to new image
                    preview_crop_mode = false;
                    preview_crop_rect = ImVec4(0, 0, 0, 0);
                    preview_crop_rect_prev = ImVec4(0, 0, 0, 0);
                    preview_crop_drag = CropDragState{};
                    if (preview_texture) {
                        if (preview_texture->GetResourceId() != 0)
                            preview_texture->Unload();
                        preview_texture->Delete();
                        preview_texture = nullptr;
                    }
                    preview_pixels.clear();
                    preview_pixels_w = 0;
                    preview_pixels_h = 0;
                }

                // Load full-resolution preview texture (not downscaled — scaling is done
                // at render time so the image fills the user-resizable window)
                if (preview_texture == nullptr) {
                    preview_texture = _renderer ? _renderer->CreateResource() : nullptr;
                }
                if (preview_texture && preview_texture->GetResourceId() == 0 &&
                    preview_index >= 0 && preview_index < (int)screenshot_items.size()) {
                    int img_w = 0, img_h = 0;
                    unsigned char* img = stbi_load(screenshot_items[preview_index].full_path.c_str(), &img_w, &img_h, nullptr, 4);
                    if (img) {
                        preview_pixels.assign(img, img + ((size_t)img_w * (size_t)img_h * 4));
                        preview_pixels_w = (uint32_t)img_w;
                        preview_pixels_h = (uint32_t)img_h;
                        preview_texture->AttachResource(preview_pixels.data(), preview_pixels_w, preview_pixels_h);
                        stbi_image_free(img);
                    }
                }

                // Display image scaled to fit available content, maintaining aspect ratio.
                bool preview_texture_ok = preview_texture && preview_texture->GetResourceId() != 0 && preview_pixels_w > 0 && preview_pixels_h > 0;
                if (preview_texture_ok) {
                    ImVec2 avail = ImGui::GetContentRegionAvail();
                    // Reserve space for the date + button bar at the bottom (only when not in crop mode)
                    if (!preview_crop_mode) {
                        float btn_h = ImGui::GetTextLineHeightWithSpacing() * 3.0f + ImGui::GetStyle().ItemSpacing.y * 4.0f;
                        avail.y -= btn_h;
                    }
                    float scale = std::min(avail.x / (float)preview_pixels_w, avail.y / (float)preview_pixels_h);
                    ImVec2 preview_display_size = ImVec2((float)preview_pixels_w * scale, (float)preview_pixels_h * scale);
                    // Center the image horizontally so portrait images don't leave a gap on the right
                    float off_x = (avail.x - preview_display_size.x) * 0.5f;
                    if (off_x > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + off_x);
                    ImVec2 preview_img_pos = ImGui::GetCursorScreenPos();
                    ImGui::Image(preview_texture->GetResourceId(), preview_display_size);

                    // If in crop mode, draw the crop editor over the image. The
                    // Confirm action creates a new pin with preview_crop_rect.
                    // Cancel exits crop mode and restores the previous rect.
                    if (preview_crop_mode) {
                        // (0,0,0,0) = no selection — user will click-and-drag.
                        // Non-zero degenerate rect: clamp to bounds as safety net.
                        if (preview_crop_rect.z <= preview_crop_rect.x
                            || preview_crop_rect.w <= preview_crop_rect.y) {
                            if (preview_crop_rect.x != 0 || preview_crop_rect.y != 0 ||
                                preview_crop_rect.z != 0 || preview_crop_rect.w != 0) {
                                preview_crop_rect.x = std::max(0.0f, std::min((float)preview_pixels_w, preview_crop_rect.x));
                                preview_crop_rect.y = std::max(0.0f, std::min((float)preview_pixels_h, preview_crop_rect.y));
                                preview_crop_rect.z = std::max(preview_crop_rect.x, std::min((float)preview_pixels_w, preview_crop_rect.z));
                                preview_crop_rect.w = std::max(preview_crop_rect.y, std::min((float)preview_pixels_h, preview_crop_rect.w));
                            }
                            // Zero rect (0,0,0,0) left as-is — means "no selection"
                        }
                        CropAction act = render_crop_editor(preview_crop_rect,
                            preview_crop_drag,
                            preview_texture->GetResourceId(),
                            preview_pixels_w, preview_pixels_h,
                            preview_img_pos, preview_display_size);
                        if (act == CropAction::Confirm) {
                            // Create a new pin with the selected crop region
                            PinnedScreenshot pin;
                            pin.id = next_pin_id++;
                            pin.path = screenshot_items[preview_index].full_path;
                            if (preview_pixels_w > 0 && preview_pixels_h > 0) {
                                pin.pixels = preview_pixels;
                                pin.pixels_w = preview_pixels_w;
                                pin.pixels_h = preview_pixels_h;
                            }
                            // Initial size = the crop region (not the full image)
                            float crop_w = std::max(1.0f, preview_crop_rect.z - preview_crop_rect.x);
                            float crop_h = std::max(1.0f, preview_crop_rect.w - preview_crop_rect.y);
                            pin.size = ImVec2(crop_w, crop_h);
                            if (pin.size.x > kContextPinMaxDim || pin.size.y > kContextPinMaxDim) {
                                float ss = std::min(kContextPinMaxDim / pin.size.x,
                                                    kContextPinMaxDim / pin.size.y);
                                pin.size.x *= ss;
                                pin.size.y *= ss;
                            }
                            if (_renderer) {
                                pin.texture = _renderer->CreateResource();
                                if (pin.texture && !pin.pixels.empty())
                                    pin.texture->AttachResource(pin.pixels.data(),
                                        pin.pixels_w, pin.pixels_h);
                            }
                            pin.crop_rect = preview_crop_rect;
                            pin.focus_requested = true;
                            pinned_screenshots.push_back(std::move(pin));

                            // Exit crop mode and close the preview
                            preview_crop_mode = false;
                            ImGui::CloseCurrentPopup();
                            clear_preview_state();
                        } else if (act == CropAction::Cancel) {
                            preview_crop_rect = preview_crop_rect_prev;
                            preview_crop_mode = false;
                        }
                    } else {
                        ImGui::Separator();

                        // Screenshot date — only shown when texture is loaded (avoids flash on navigation)
                        if (!screenshot_items.empty() && preview_index >= 0 && preview_index < (int)screenshot_items.size()) {
                            auto& src_item = screenshot_items[preview_index];
                            if (src_item.mtime > 0) {
                                char time_buf[64];
                                struct tm local_tm{};
#ifdef _MSC_VER
                                localtime_s(&local_tm, &src_item.mtime);
#else
                                localtime_r(&src_item.mtime, &local_tm);
#endif
                                size_t written = std::strftime(time_buf, sizeof(time_buf), settings->overlay_appearance.screenshot_datetime_format.c_str(), &local_tm);
                                if (!written) {
                                    std::strftime(time_buf, sizeof(time_buf), "%Y/%m/%d - %H:%M:%S", &local_tm);
                                }
                                ImGui::TextUnformatted(time_buf);
                            } else {
                                ImGui::TextUnformatted(src_item.filename.c_str());
                            }
                        }

                        // Button bar: < Prev | Pin  Crop  Delete | Next >
                        ImGui::BeginGroup();

                        // Prev — always visible, wraps to last
                        if (ImGui::Button(translationPrev[current_language])) {
                            if (preview_index <= 0)
                                preview_index = (int)screenshot_items.size() - 1;
                            else
                                preview_index--;
                        }
                        ImGui::SameLine();

                        ImGui::Text("|");
                        ImGui::SameLine();

                        if (ImGui::Button(translationPin[current_language])) {
                            PinnedScreenshot pin;
                            pin.id = next_pin_id++;
                            pin.path = screenshot_items[preview_index].full_path;

                            // Repurpose the already-loaded preview pixels to avoid a second stbi_load
                            if (preview_pixels_w > 0 && preview_pixels_h > 0) {
                                pin.pixels = preview_pixels; // copies — small enough for a single frame
                                pin.pixels_w = preview_pixels_w;
                                pin.pixels_h = preview_pixels_h;
                            } else {
                                int img_w = 0, img_h = 0;
                                unsigned char* img = stbi_load(pin.path.c_str(), &img_w, &img_h, nullptr, 4);
                                if (img) {
                                    pin.pixels.assign(img, img + ((size_t)img_w * (size_t)img_h * 4));
                                    pin.pixels_w = (uint32_t)img_w;
                                    pin.pixels_h = (uint32_t)img_h;
                                    stbi_image_free(img);
                                }
                            }

                            // Same initial sizing as context-menu pin (kContextPinMaxDim)
                            pin.size = ImVec2((float)pin.pixels_w, (float)pin.pixels_h);
                            if (pin.size.x > kContextPinMaxDim || pin.size.y > kContextPinMaxDim) {
                                float scale = std::min(kContextPinMaxDim / pin.size.x,
                                                       kContextPinMaxDim / pin.size.y);
                                pin.size.x *= scale;
                                pin.size.y *= scale;
                            }

                            if (_renderer) {
                                pin.texture = _renderer->CreateResource();
                                if (pin.texture && !pin.pixels.empty())
                                    pin.texture->AttachResource(pin.pixels.data(), pin.pixels_w, pin.pixels_h);
                            }
                            pin.focus_requested = true;
                            pinned_screenshots.push_back(std::move(pin));

                            // Leave preview open — pin is immediately visible in its own window
                        }
                        ImGui::SameLine();

                        if (ImGui::Button(translationCrop[current_language])) {
                            preview_crop_rect_prev = preview_crop_rect;
                            preview_crop_mode = true;
                        }
                        ImGui::SameLine();

                        if (!preview_delete_pending && ImGui::Button(translationDelete[current_language])) {
                            preview_delete_pending = true;
                        }
                        ImGui::SameLine();

                        ImGui::Text("|");
                        ImGui::SameLine();

                        // Next — always visible, wraps to first
                        if (ImGui::Button(translationNext[current_language])) {
                            if (preview_index >= (int)screenshot_items.size() - 1)
                                preview_index = 0;
                            else
                                preview_index++;
                        }

                        ImGui::EndGroup();
                    }

                    // Inline delete confirmation (avoids stacking modals which closes the preview)
                    if (preview_delete_pending) {
                        ImGui::Separator();
                        ImGui::Text(translationDeleteThisScreenshot[current_language]);
                        ImGui::SameLine();
                        if (ImGui::Button(translationYes[current_language])) {
                            preview_delete_pending = false;
                            // Perform the delete inline
                            auto& del_item = screenshot_items[preview_index];
                            std::string base_path = local_storage->get_path(Local_Storage::screenshots_folder) + PATH_SEPARATOR;
                            std::string filename;
                            if (del_item.full_path.find(base_path) == 0) {
                                filename = del_item.full_path.substr(base_path.size());
                            } else {
                                auto pos = del_item.full_path.find_last_of("/\\");
                                filename = (pos != std::string::npos) ? del_item.full_path.substr(pos + 1) : del_item.full_path;
                            }
                            if (!filename.empty()) {
                                local_storage->file_delete(Local_Storage::screenshots_folder, filename);
                                std::string json_name = filename.substr(0, filename.size() - 4) + ".json";
                                local_storage->file_delete(Local_Storage::screenshots_folder, json_name);
                            }
                            // Remove pin if the deleted file was pinned
                            for (auto pit = pinned_screenshots.begin(); pit != pinned_screenshots.end(); ) {
                                if (pit->path == del_item.full_path) {
                                    if (pit->texture) {
                                        if (pit->texture->GetResourceId() != 0)
                                            pit->texture->Unload();
                                        pit->texture->Delete();
                                    }
                                    pit = pinned_screenshots.erase(pit);
                                } else {
                                    ++pit;
                                }
                            }
                            // Refresh and advance to next
                            refresh_screenshots_list();
                            if (screenshot_items.empty()) {
                                ImGui::CloseCurrentPopup();
                                clear_preview_state();
                            } else {
                                if (preview_index >= (int)screenshot_items.size())
                                    preview_index = (int)screenshot_items.size() - 1;
                                preview_screenshot_path = screenshot_items[preview_index].full_path;
                                if (preview_texture) {
                                    if (preview_texture->GetResourceId() != 0)
                                        preview_texture->Unload();
                                    preview_texture->Delete();
                                    preview_texture = nullptr;
                                }
                                preview_pixels.clear();
                                preview_pixels_w = 0;
                                preview_pixels_h = 0;
                            }
                        }
                        ImGui::SameLine();
                        if (ImGui::Button(translationNo[current_language])) {
                            preview_delete_pending = false;
                        }
                    }
                }

                ImGui::EndPopup();
            } else {
                // BeginPopupModal returned false. Only clear state if the popup is
                // truly closed (X/Escape), not just covered by another window like a new pin.
                if (preview_open_active && !ImGui::IsPopupOpen(translationScreenshotPreview[current_language])) {
                    clear_preview_state();
                }
            }
            // X button on modal title bar → ImGui sets preview_modal_open to false
            if (!preview_modal_open && preview_open_active) {
                clear_preview_state();
            }
        }

        // -- Delete confirmation modal --
        if (show_delete_confirmation || delete_confirm_open_active) {
            if (show_delete_confirmation) {
                ImGui::OpenPopup(translationConfirmDelete[current_language]);
                delete_confirm_open_active = true;
                show_delete_confirmation = false; // consumed - the active flag carries the state
            }
            if (ImGui::BeginPopupModal(translationConfirmDelete[current_language], nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                if (delete_all_selected) {
                    ImGui::Text(translationDeleteAllScelectedScreenshots[current_language]);
                } else {
                    ImGui::Text(translationDeleteThisScreenshot[current_language]);
                }
                ImGui::Separator();
                if (ImGui::Button(translationYes[current_language])) {
                    if (delete_all_selected) {
                        // Delete all selected
                        for (auto& item : screenshot_items) {
                            if (!item.selected) continue;
                            local_storage->file_delete(Local_Storage::screenshots_folder, item.filename);
                            // Also delete the .json metadata if it exists
                            std::string json_name = item.filename.substr(0, item.filename.size() - 4) + ".json";
                            local_storage->file_delete(Local_Storage::screenshots_folder, json_name);
                        }
                        refresh_screenshots_list();
                        // Remove pins for files that no longer exist
                        for (auto it = pinned_screenshots.begin(); it != pinned_screenshots.end(); ) {
                            bool exists = false;
                            for (auto& si : screenshot_items) {
                                if (si.full_path == it->path) { exists = true; break; }
                            }
                            if (!exists) {
                                if (it->texture) {
                                    if (it->texture->GetResourceId() != 0)
                                        it->texture->Unload();
                                    it->texture->Delete();
                                }
                                it = pinned_screenshots.erase(it);
                            } else {
                                ++it;
                            }
                        }
                    } else if (!single_delete_path.empty()) {
                        // Find filename from path
                        std::string path = local_storage->get_path(Local_Storage::screenshots_folder) + PATH_SEPARATOR;
                        std::string filename;
                        if (single_delete_path.find(path) == 0) {
                            filename = single_delete_path.substr(path.size());
                        } else {
                            // Try just the basename
                            auto pos = single_delete_path.find_last_of("/\\");
                            filename = (pos != std::string::npos) ? single_delete_path.substr(pos + 1) : single_delete_path;
                        }
                        if (!filename.empty()) {
                            local_storage->file_delete(Local_Storage::screenshots_folder, filename);
                            std::string json_name = filename.substr(0, filename.size() - 4) + ".json";
                            local_storage->file_delete(Local_Storage::screenshots_folder, json_name);
                        }
                        refresh_screenshots_list();
                        // Remove pin if the deleted file was pinned
                        for (auto it = pinned_screenshots.begin(); it != pinned_screenshots.end(); ) {
                            if (it->path == single_delete_path) {
                                if (it->texture) {
                                    if (it->texture->GetResourceId() != 0)
                                        it->texture->Unload();
                                    it->texture->Delete();
                                }
                                it = pinned_screenshots.erase(it);
                            } else {
                                ++it;
                            }
                        }
                    }
                    single_delete_path.clear();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button(translationNo[current_language])) {
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            } else {
                if (delete_confirm_open_active) {
                    // User closed it (Yes or No handled inside the modal). Clear state.
                    show_delete_confirmation = false;
                    single_delete_path.clear();
                    delete_all_selected = false;
                    delete_confirm_open_active = false;
                }
            }
        }
    }
    ImGui::End();

    if (style_color_stack) ImGui::PopStyleColor(style_color_stack);
    ImGui::PopFont();
}

// -- Pin helpers --
void Steam_Overlay::unpin_screenshot(uint64_t id)
{
    for (auto it = pinned_screenshots.begin(); it != pinned_screenshots.end(); ++it) {
        if (it->id == id) {
            if (it->texture) {
                if (it->texture->GetResourceId() != 0)
                    it->texture->Unload();
                it->texture->Delete();
            }
            pinned_screenshots.erase(it);
            return;
        }
    }
}

void Steam_Overlay::unpin_all_screenshots()
{
    for (auto& pin : pinned_screenshots) {
        if (pin.texture) {
            if (pin.texture->GetResourceId() != 0)
                pin.texture->Unload();
            pin.texture->Delete();
        }
    }
    pinned_screenshots.clear();
}

// -- Floating pinned screenshots --

// Render the crop-rectangle editor overlay. The caller renders the FULL
// image with UV (0,0)-(1,1) at img_min/img_size before calling this. This
// function draws:
//   1) a dim layer over the whole image,
//   2) the image AGAIN, clipped to the selection rect, so the selection
//      region looks "un-dimmed" while everything else is darkened,
//   3) a bright border and 8 drag handles,
//   4) a small toolbar with Confirm and Cancel buttons.
// `tex_id` is the texture's GPU resource ID used for step 2.
// `rect` is in source-pixel coordinates and is mutated in place. Returns
// Active until the user clicks Confirm or Cancel.
Steam_Overlay::CropAction Steam_Overlay::render_crop_editor(
    ImVec4& rect, CropDragState& st,
    ImTextureID tex_id,
    uint32_t src_w, uint32_t src_h,
    ImVec2 img_min, ImVec2 img_size)
{
    constexpr float kMinCropPx = 20.0f;
    constexpr float kHandlePx = 8.0f;
    constexpr float kHandleHit = 10.0f;     // generous hit area for handles

    if (src_w == 0 || src_h == 0 || img_size.x <= 0 || img_size.y <= 0)
        return CropAction::Active;

    // Helper: convert source pixel coords -> screen rect
    auto src_to_screen = [&](ImVec4 r) -> ImVec4 {
        float sx = img_size.x / (float)src_w;
        float sy = img_size.y / (float)src_h;
        return ImVec4(img_min.x + r.x * sx,
                      img_min.y + r.y * sy,
                      img_min.x + r.z * sx,
                      img_min.y + r.w * sy);
    };
    // Helper: convert screen point -> source pixel coords
    auto screen_to_src = [&](ImVec2 p) -> ImVec2 {
        float sx = (float)src_w / img_size.x;
        float sy = (float)src_h / img_size.y;
        return ImVec2((p.x - img_min.x) * sx,
                      (p.y - img_min.y) * sy);
    };
    // Helper: clamp rect to image bounds
    auto clamp_rect = [&](ImVec4 r) -> ImVec4 {
        // When clamping x/y to 0, shift z/w by the same delta so the rect
        // keeps its original width/height instead of collapsing to the
        // minimum size.  This prevents a visible "collapse" when the user
        // body-drags the selection off the left or top edge.
        if (r.x < 0) {
            r.z -= r.x;     // r.x is negative, so this adds |r.x| to r.z
            r.x = 0;
        }
        if (r.y < 0) {
            r.w -= r.y;     // r.y is negative, so this adds |r.y| to r.w
            r.y = 0;
        }
        if (r.z > (float)src_w) r.z = (float)src_w;
        if (r.w > (float)src_h) r.w = (float)src_h;
        // Enforce minimum size
        if (r.z - r.x < kMinCropPx) {
            float c = (r.x + r.z) * 0.5f;
            r.x = std::max(0.0f, c - kMinCropPx * 0.5f);
            r.z = std::min((float)src_w, r.x + kMinCropPx);
        }
        if (r.w - r.y < kMinCropPx) {
            float c = (r.y + r.w) * 0.5f;
            r.y = std::max(0.0f, c - kMinCropPx * 0.5f);
            r.w = std::min((float)src_h, r.y + kMinCropPx);
        }
        return r;
    };

    ImDrawList* dl = ImGui::GetWindowDrawList();

    // 1) Dim overlay over the whole image
    dl->AddRectFilled(img_min,
                      ImVec2(img_min.x + img_size.x, img_min.y + img_size.y),
                      IM_COL32(0, 0, 0, 140));

    // 2) Selection rect (clamped, drawn in screen coords)
    rect = clamp_rect(rect);
    ImVec4 sel_screen = src_to_screen(rect);
    ImVec2 s0(sel_screen.x, sel_screen.y);
    ImVec2 s1(sel_screen.z, sel_screen.w);

    // Redraw the image in the selection area so the dim layer doesn't
    // cover it. UV is mapped from the source's crop region.
    if (tex_id) {
        ImVec2 uv0(rect.x / (float)src_w, rect.y / (float)src_h);
        ImVec2 uv1(rect.z / (float)src_w, rect.w / (float)src_h);
        dl->AddImage(tex_id, s0, s1, uv0, uv1,
                     IM_COL32(255, 255, 255, 255));
    } else {
        // Fallback: just a translucent white wash so the user can see the
        // selection area is "different" from the dim surroundings.
        dl->AddRectFilled(s0, s1, IM_COL32(255, 255, 255, 30));
    }
    // Border
    dl->AddRect(s0, s1, IM_COL32(255, 255, 255, 255), 0.0f, 0, 2.0f);

    // 3) 8 handles (4 corners + 4 edge midpoints)
    ImVec2 corners[8] = {
        ImVec2(s0.x, s0.y),                 // 0: TL
        ImVec2(s1.x, s0.y),                 // 1: TR
        ImVec2(s1.x, s1.y),                 // 2: BR
        ImVec2(s0.x, s1.y),                 // 3: BL
        ImVec2((s0.x + s1.x) * 0.5f, s0.y), // 4: T
        ImVec2(s1.x, (s0.y + s1.y) * 0.5f), // 5: R
        ImVec2((s0.x + s1.x) * 0.5f, s1.y), // 6: B
        ImVec2(s0.x, (s0.y + s1.y) * 0.5f), // 7: L
    };
    for (int i = 0; i < 8; ++i) {
        dl->AddRectFilled(
            ImVec2(corners[i].x - kHandlePx * 0.5f, corners[i].y - kHandlePx * 0.5f),
            ImVec2(corners[i].x + kHandlePx * 0.5f, corners[i].y + kHandlePx * 0.5f),
            IM_COL32(255, 255, 255, 255));
        dl->AddRect(
            ImVec2(corners[i].x - kHandlePx * 0.5f, corners[i].y - kHandlePx * 0.5f),
            ImVec2(corners[i].x + kHandlePx * 0.5f, corners[i].y + kHandlePx * 0.5f),
            IM_COL32(0, 0, 0, 255), 0.0f, 0, 1.0f);
    }

    // 4) Toolbar (Confirm/Cancel) — rendered directly in the parent window
    //    (no separate child window) to avoid input-routing issues where
    //    clicks on the image get intercepted by the parent window's title
    //    bar or the toolbar steals focus.  The background is drawn first
    //    (via the draw list) so the buttons render on top of it.
    const float tb_fp_x = 6.0f, tb_fp_y = 4.0f;
    const float tb_gap = ImGui::GetStyle().ItemSpacing.x;
    const ImVec2 confirm_sz = ImGui::CalcTextSize(translationConfirm[current_language]);
    const ImVec2 cancel_sz  = ImGui::CalcTextSize(translationCancel[current_language]);
    const float tb_w = (confirm_sz.x + tb_fp_x * 2) + tb_gap
                     + (cancel_sz.x  + tb_fp_x * 2);
    const float tb_h = std::max(confirm_sz.y, cancel_sz.y) + tb_fp_y * 2;
    const ImVec2 tb_tl = img_min;
    const ImVec2 tb_br(tb_tl.x + tb_w, tb_tl.y + tb_h);

    // Draw background rounded rect BEFORE buttons so they stack on top
    dl->AddRectFilled(tb_tl, tb_br, IM_COL32(0, 0, 0, 178), 4.0f);

    // Render buttons into the parent window at the toolbar position
    ImGui::SetCursorScreenPos(tb_tl);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(tb_fp_x, tb_fp_y));
    ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1, 1, 1, 0.15f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(1, 1, 1, 0.25f));
    ImGui::PushStyleColor(ImGuiCol_Text,          ImVec4(1, 1, 1, 1));

    CropAction action = CropAction::Active;
    if (ImGui::Button(translationConfirm[current_language])) {
        action = CropAction::Confirm;
    }
    ImGui::SameLine();
    if (ImGui::Button(translationCancel[current_language])) {
        action = CropAction::Cancel;
    }

    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar();

    ImVec2 toolbar_min = tb_tl;
    ImVec2 toolbar_max = tb_br;

    // 5) Mouse input — skip clicks that fall inside the toolbar so the
    //    Confirm/Cancel buttons aren't treated as crop drags.
    ImVec2 mouse = ImGui::GetMousePos();
    bool mouse_in_toolbar = mouse.x >= toolbar_min.x && mouse.x <= toolbar_max.x
                         && mouse.y >= toolbar_min.y && mouse.y <= toolbar_max.y;
    bool mouse_in_image = !mouse_in_toolbar
                       && mouse.x >= img_min.x && mouse.x <= img_min.x + img_size.x
                       && mouse.y >= img_min.y && mouse.y <= img_min.y + img_size.y;
    bool mouse_down = ImGui::IsMouseDown(0);
    bool mouse_clicked = ImGui::IsMouseClicked(0);

    // Determine which handle (if any) the mouse is over
    int hit_handle = -1;
    if (mouse_in_image) {
        for (int i = 0; i < 8; ++i) {
            if (fabsf(mouse.x - corners[i].x) <= kHandleHit * 0.5f
             && fabsf(mouse.y - corners[i].y) <= kHandleHit * 0.5f) {
                hit_handle = i;
                break;
            }
        }
    }
    st.handle_hover = hit_handle;

    // Cursor feedback based on what's being hovered
    if (st.dragging) {
        if (st.handle == 8) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        else if (st.handle >= 0 && st.handle <= 3) {
            // Diagonal resize cursors
            int diag = (st.handle == 0 || st.handle == 2) ? 0 : 1;
            ImGui::SetMouseCursor(diag == 0 ? ImGuiMouseCursor_ResizeNWSE : ImGuiMouseCursor_ResizeNESW);
        } else if (st.handle >= 4 && st.handle <= 7) {
            ImGui::SetMouseCursor((st.handle == 4 || st.handle == 6)
                ? ImGuiMouseCursor_ResizeNS : ImGuiMouseCursor_ResizeEW);
        }
    } else if (hit_handle >= 0) {
        if (hit_handle <= 3) {
            int diag = (hit_handle == 0 || hit_handle == 2) ? 0 : 1;
            ImGui::SetMouseCursor(diag == 0 ? ImGuiMouseCursor_ResizeNWSE : ImGuiMouseCursor_ResizeNESW);
        } else if (hit_handle >= 4 && hit_handle <= 7) {
            ImGui::SetMouseCursor((hit_handle == 4 || hit_handle == 6)
                ? ImGuiMouseCursor_ResizeNS : ImGuiMouseCursor_ResizeEW);
        }
    } else if (mouse_in_image && mouse.x >= s0.x && mouse.x <= s1.x
            && mouse.y >= s0.y && mouse.y <= s1.y) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }

    if (!st.dragging) {
        if (mouse_clicked && mouse_in_image) {
            if (hit_handle >= 0) {
                // Start handle drag
                st.dragging = true;
                st.handle = hit_handle;
                st.start = mouse;
                // Anchor: for corners, opposite corner. For edges, we
                // preserve the opposite edge automatically by only mutating
                // the dragged edge in the drag code below, so anchor isn't
                // needed for edges.
                if (hit_handle == 0) st.anchor = ImVec2(rect.z, rect.w);
                else if (hit_handle == 1) st.anchor = ImVec2(rect.x, rect.w);
                else if (hit_handle == 2) st.anchor = ImVec2(rect.x, rect.y);
                else if (hit_handle == 3) st.anchor = ImVec2(rect.z, rect.y);
            } else if (mouse.x >= s0.x && mouse.x <= s1.x
                    && mouse.y >= s0.y && mouse.y <= s1.y) {
                // Start body move
                st.dragging = true;
                st.handle = 8;
                ImVec2 src_mouse = screen_to_src(mouse);
                st.anchor = ImVec2(src_mouse.x - rect.x, src_mouse.y - rect.y);
            } else {
                // Click outside selection: start a fresh draw anchored at the
                // click. The user drags to define the area.
                ImVec2 src_mouse = screen_to_src(mouse);
                st.dragging = true;
                st.handle = 9;  // 9 = initial-draw mode
                rect = ImVec4(src_mouse.x, src_mouse.y, src_mouse.x, src_mouse.y);
                st.anchor = src_mouse;
            }
        }
    } else {
        // In-progress drag
        if (!mouse_down) {
            st.dragging = false;
            st.handle = -1;
        } else if (st.handle == 8) {
            // Body move
            ImVec2 src_mouse = screen_to_src(mouse);
            float w = rect.z - rect.x;
            float h = rect.w - rect.y;
            float nx = src_mouse.x - st.anchor.x;
            float ny = src_mouse.y - st.anchor.y;
            rect = ImVec4(nx, ny, nx + w, ny + h);
        } else if (st.handle == 9) {
            // Initial draw
            ImVec2 src_mouse = screen_to_src(mouse);
            rect = ImVec4(st.anchor.x, st.anchor.y, src_mouse.x, src_mouse.y);
            // Normalize in case the user drags right-to-left or bottom-to-top
            if (rect.z < rect.x) std::swap(rect.x, rect.z);
            if (rect.w < rect.y) std::swap(rect.y, rect.w);
        } else {
        // Handle drag. Corners (0-3) use the stored anchor; edges (4-7)
        // mutate only the dragged edge and preserve the rest of the rect.
        ImVec2 src_mouse = screen_to_src(mouse);
        float ax = st.anchor.x, ay = st.anchor.y;
        float mx = src_mouse.x, my = src_mouse.y;
        switch (st.handle) {
            case 0: rect = ImVec4(mx, my, ax, ay); break; // TL drag
            case 1: rect = ImVec4(ax, my, mx, ay); break; // TR drag
            case 2: rect = ImVec4(ax, ay, mx, my); break; // BR drag
            case 3: rect = ImVec4(mx, ay, ax, my); break; // BL drag
            case 4: rect = ImVec4(rect.x, my, rect.z, rect.w); break; // T
            case 5: rect = ImVec4(rect.x, rect.y, mx, rect.w); break; // R
            case 6: rect = ImVec4(rect.x, rect.y, rect.z, my); break; // B
            case 7: rect = ImVec4(mx, rect.y, rect.z, rect.w); break; // L
        }
        // Normalize in case the drag inverted the rect
        if (rect.z < rect.x) std::swap(rect.x, rect.z);
        if (rect.w < rect.y) std::swap(rect.y, rect.w);
        }
    }

    rect = clamp_rect(rect);
    return action;
}

void Steam_Overlay::render_pinned_screenshot()
{
    if (pinned_screenshots.empty())
        return;

    ImGui::PushFont(font_default);

    // Track overlay state transitions once — applies to all pin windows.
    static bool prev_overlay_state = false;
    bool overlay_opened = show_overlay && !prev_overlay_state;
    bool overlay_closed = !show_overlay && prev_overlay_state;
    prev_overlay_state = show_overlay;

    // Window-decoration overhead (needed for stable sizing)
    const float pad_x = 2.0f * ImGui::GetStyle().WindowPadding.x;
    const float pad_y = 2.0f * ImGui::GetStyle().WindowPadding.y;
    const float title_bar_h = show_overlay ? ImGui::GetFrameHeight() : 0;
    // Controls (separator + opacity slider) — accurately measured so no gap shows
    const float controls_h = ImGui::GetFrameHeightWithSpacing()        // slider + its trailing spacing
        + ImGui::GetStyle().ItemSpacing.y;                              // spacing above separator

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse;
    if (!show_overlay) {
        flags |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove
               | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoTitleBar
               | ImGuiWindowFlags_NoScrollbar
               | ImGuiWindowFlags_NoBringToFrontOnFocus
               | ImGuiWindowFlags_NoFocusOnAppearing
               | ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoNavInputs;
    } else {
        flags |= ImGuiWindowFlags_NoScrollbar;
    }

    // Phase 1: render each pin in its own window
    for (auto& pin : pinned_screenshots) {
        if (!pin.texture || pin.texture->GetResourceId() == 0)
            continue;

        char wnd_id[64];
        snprintf(wnd_id, sizeof(wnd_id), translationPinnedScreenshots[current_language],
                 (unsigned long long)pin.id);

        // Position (deferred until first manual move)
        bool first_frame = !pin.pos_set;

        // Always snap window to image display size when not actively resizing
        // (lets user resize while mouse is held, trims excess on release)
        bool mouse_down = ImGui::IsMouseDown(0);
        if (!mouse_down || first_frame) {
            ImVec2 img = pin.image_disp;
            bool valid = img.x >= 50.0f && img.y >= 30.0f;
            if (!valid && pin.pixels_w > 0 && pin.pixels_h > 0 && pin.size.x > 0 && pin.size.y > 0) {
                // Fallback: derive from pin.size via aspect ratio.
                // If no crop rect set, use the full image dimensions.
                float fw = (float)pin.pixels_w, fh = (float)pin.pixels_h;
                float crop_w = (pin.crop_rect.z > pin.crop_rect.x)
                             ? (pin.crop_rect.z - pin.crop_rect.x) : fw;
                float crop_h = (pin.crop_rect.w > pin.crop_rect.y)
                             ? (pin.crop_rect.w - pin.crop_rect.y) : fh;
                crop_w = std::max(1.0f, crop_w);
                crop_h = std::max(1.0f, crop_h);
                float s = std::min(pin.size.x / crop_w, pin.size.y / crop_h);
                img = ImVec2(crop_w * s, crop_h * s);
                valid = img.x >= 50.0f && img.y >= 30.0f;
            }
            if (!valid) {
                img = ImVec2(std::max(pin.size.x, 50.0f), std::max(pin.size.y, 30.0f));
            }

            // New outer window size after snap
            ImVec2 new_size = show_overlay
                ? ImVec2(img.x + pad_x, img.y + controls_h + pad_y + title_bar_h)
                : ImVec2(img.x + pad_x, img.y + pad_y);

            // Re-center window on the image so both left and right edges
            // adjust toward the image when the resize grip is released.
            // pin.size is the content area from the previous frame; the
            // previous outer size adds the same overhead we just applied.
            if (pin.size.x > 0 && pin.size.y > 0) {
                pin.pos.x += (pin.size.x - img.x) * 0.5f;
                pin.pos.y += (pin.size.y - img.y) * 0.5f;
            }

            ImGui::SetNextWindowPos(pin.pos, ImGuiCond_Always);

            // Hysteresis: only change window size when the difference is
            // meaningful (>0.5px).  The snap+rendering feedback loop
            // (SetNextWindowSize → outer → avail → image_disp → new_size)
            // can accumulate sub-pixel float error frame by frame,
            // causing continuous visible shrinking/growing.  Skipping
            // SetNextWindowSize when the change is negligible locks the
            // window to its current actual size and breaks the loop.
            if (first_frame ||
                pin.last_outer.x == 0.0f || pin.last_outer.y == 0.0f ||
                fabsf(new_size.x - pin.last_outer.x) > 0.5f ||
                fabsf(new_size.y - pin.last_outer.y) > 0.5f) {
                ImGui::SetNextWindowSize(new_size, ImGuiCond_Always);
            }
        } else {
            ImGui::SetNextWindowPos(pin.pos, first_frame
                ? ImGuiCond_Always : ImGuiCond_FirstUseEver);
        }
        pin.pos_set = true;

        ImGui::SetNextWindowSizeConstraints(ImVec2(100, 60), ImVec2(8192, 8192));
        ImGui::SetNextWindowBgAlpha(pin.opacity);

        // In crop mode, prevent the user from accidentally moving/resizing the
        // pin window (window movement during drag-to-select is confusing).
        ImGuiWindowFlags crop_flags = flags;
        if (pin.crop_mode) {
            crop_flags |= ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize;
        }

        if (ImGui::Begin(wnd_id, &pin.open, crop_flags)) {
            // Bring pin to front when requested (new pin, overlay opens)
            if (overlay_opened || pin.focus_requested) {
                ImGui::SetWindowFocus(wnd_id);
                pin.focus_requested = false;
            }

            ImVec2 avail = ImGui::GetContentRegionAvail();
            float image_avail_y = show_overlay ? avail.y - controls_h : avail.y;

            // Normalize crop_rect: (0,0,0,0) = no crop (show full image).
            // Non-zero but inverted rects are clamped to image bounds as a safety net.
            if (pin.crop_rect.z <= pin.crop_rect.x || pin.crop_rect.w <= pin.crop_rect.y) {
                if (pin.crop_rect.x != 0 || pin.crop_rect.y != 0 ||
                    pin.crop_rect.z != 0 || pin.crop_rect.w != 0) {
                    // Non-zero degenerate rect — clamp to bounds
                    pin.crop_rect.x = std::max(0.0f, std::min((float)pin.pixels_w,  pin.crop_rect.x));
                    pin.crop_rect.y = std::max(0.0f, std::min((float)pin.pixels_h,  pin.crop_rect.y));
                    pin.crop_rect.z = std::max(pin.crop_rect.x, std::min((float)pin.pixels_w,  pin.crop_rect.z));
                    pin.crop_rect.w = std::max(pin.crop_rect.y, std::min((float)pin.pixels_h,  pin.crop_rect.w));
                }
                // Zero rect (0,0,0,0) is left as-is — means "no crop"
            }

            // In crop_mode we render the FULL image so the user can see the source
            // to crop from; the dim overlay + selection rect is drawn on top.
            // Otherwise we render only the cropped region via UV mapping.
            // (0,0,0,0) crop_rect = no crop = show full image.
            bool has_crop = pin.crop_rect.z > pin.crop_rect.x
                         && pin.crop_rect.w > pin.crop_rect.y;
            float src_w = (pin.crop_mode || !has_crop) ? (float)pin.pixels_w
                                                       : (pin.crop_rect.z - pin.crop_rect.x);
            float src_h = (pin.crop_mode || !has_crop) ? (float)pin.pixels_h
                                                       : (pin.crop_rect.w - pin.crop_rect.y);
            ImVec2 uv0 = (pin.crop_mode || !has_crop) ? ImVec2(0, 0)
                                                       : ImVec2(pin.crop_rect.x / (float)pin.pixels_w,
                                                                pin.crop_rect.y / (float)pin.pixels_h);
            ImVec2 uv1 = (pin.crop_mode || !has_crop) ? ImVec2(1, 1)
                                                       : ImVec2(pin.crop_rect.z / (float)pin.pixels_w,
                                                                pin.crop_rect.w / (float)pin.pixels_h);

            // Draw image at correct aspect ratio within available space
            ImVec2 img_screen_pos = ImVec2(0, 0);
            ImVec2 img_screen_size = ImVec2(0, 0);
            if (pin.pixels_w > 0 && pin.pixels_h > 0 && avail.x > 0 && image_avail_y > 0
                && src_w > 0 && src_h > 0) {
                float scale = std::min(avail.x / src_w, image_avail_y / src_h);
                float disp_w = src_w * scale;
                float disp_h = src_h * scale;

                // Snap the constrained axis to the exact avail dimension to
                // prevent float-arithmetic drift: src_w * (avail.x / src_w)
                // may not equal avail.x exactly in IEEE 754, causing a tiny
                // sub-pixel error every frame that compounds.
                if (avail.x * src_h <= image_avail_y * src_w)
                    disp_w = avail.x;   // width-constrained
                else
                    disp_h = image_avail_y;  // height-constrained

                float off_x = (avail.x - disp_w) * 0.5f;
                if (off_x > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + off_x);

                ImDrawList* dl = ImGui::GetWindowDrawList();
                ImVec2 p0 = ImGui::GetCursorScreenPos();
                dl->AddImage(pin.texture->GetResourceId(), p0,
                    ImVec2(p0.x + disp_w, p0.y + disp_h),
                    uv0, uv1,
                    IM_COL32(255, 255, 255, (int)(pin.opacity * 255.0f)));
                ImGui::Dummy(ImVec2(disp_w, disp_h));

                // Track actual image display size for closed-state shrink-wrapping
                pin.image_disp = ImVec2(disp_w, disp_h);
                img_screen_pos = p0;
                img_screen_size = ImVec2(disp_w, disp_h);
            }

            if (pin.crop_mode) {
                if (img_screen_size.x > 0 && img_screen_size.y > 0
                    && pin.pixels_w > 0 && pin.pixels_h > 0) {
                    ImTextureID tex = pin.texture ? pin.texture->GetResourceId() : 0;
                    CropAction act = render_crop_editor(pin.crop_rect, pin.crop_drag,
                        tex, pin.pixels_w, pin.pixels_h,
                        img_screen_pos, img_screen_size);
                    if (act == CropAction::Confirm) {
                        // Clamp the final rect to source bounds (clamp_rect is
                        // already called inside render_crop_editor, so this is
                        // a no-op safety net)
                        pin.crop_mode = false;
                        pin.focus_requested = false;
                        // Reset image_disp so the next frame recalculates the
                        // window size from the (now smaller) crop_rect instead
                        // of reusing the last crop-mode full-image size.
                        pin.image_disp = ImVec2(0, 0);
                    } else if (act == CropAction::Cancel) {
                        pin.crop_rect = pin.crop_rect_prev;
                        pin.crop_mode = false;
                    }
                }
            } else if (show_overlay) {
                ImGui::Separator();
                ImGui::SliderFloat(translationOpacity[current_language], &pin.opacity, 0.1f, 1.0f, "%.2f");
                ImGui::SameLine();
                if (ImGui::Button(translationCrop[current_language])) {
                    pin.crop_rect_prev = pin.crop_rect;
                    pin.crop_mode = true;
                }
            }

            if (show_overlay) {
                pin.pos = ImGui::GetWindowPos();
                // Use the actual content region avail (from GetContentRegionAvail)
                // instead of deriving from outer size minus estimated overhead,
                // so there is zero mismatch between what the rendering sees
                // and what the snap uses for sizing and re-centering next frame.
                pin.size = ImVec2(avail.x, image_avail_y);
                if (pin.size.x < 50.0f) pin.size.x = 50.0f;
                if (pin.size.y < 30.0f) pin.size.y = 30.0f;
            } else {
                // Track position and size even with overlay closed so the first
                // overlay-on frame doesn't work with stale values.
                pin.pos = ImGui::GetWindowPos();
                pin.size = ImVec2(avail.x, avail.y);
            }
            // Record the actual window outer size for the next frame's
            // hysteresis comparison.  Must come after the window has been
            // fully sized and positioned by ImGui::Begin+SetNextWindowSize.
            pin.last_outer = ImGui::GetWindowSize();
        }
        ImGui::End();
    }

    // Phase 2: remove any pins whose X button was clicked
    for (auto it = pinned_screenshots.begin(); it != pinned_screenshots.end(); ) {
        if (!it->open) {
            if (it->texture) {
                if (it->texture->GetResourceId() != 0)
                    it->texture->Unload();
                it->texture->Delete();
            }
            it = pinned_screenshots.erase(it);
        } else {
            ++it;
        }
    }

    ImGui::PopFont();
}


#endif
