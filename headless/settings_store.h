// SPDX-License-Identifier: GPL-3.0-or-later
// Everything the launcher remembers, in one JSON file (config/eglantineps5.json):
//
//   {
//     "version": 1,
//     "video": { "renderer": "vulkan", "fps_overlay": true, "fps_overlay_size": "regular",
//                "fps_overlay_corner": "top_left", "fps_overlay_fields": 3791, "resolution": "1x",
//                "upscaling_filter": "bilinear", "refresh_rate": "60",
//                "output_resolution": "1080p", "frame_gen": true,
//                "frame_gen_type": "mihawk", "frame_gen_target": "auto",
//                "frame_gen_default": "mihawk" },
//     "audio": { "volume": 100, "mute": false, "menu_volume": 70, "menu_music": "",
//                "home_music": "", "music_volume": 60, "sound_output": "auto" },
//     "controls": { "vibration": true, "vibration_strength": 100, "rumble_feel": "faithful",
//                   "menu_rumble": "normal", "mapping": { "a": "cross", "b": "circle" } },
//     "system": { "language": "en-US" },
//     "accessibility": { "large_text": false, "high_contrast": false, "reduce_motion": false },
//     "launcher": { "theme": "slate", "accent": "", "focus_motion": "", "interface_sounds": "",
//                   "background": "tree-house",   (the app's background picture, by id)
//                   "surfaces": "",   (the theme, by id: look_style.cpp; "": the character's)
//                   "darker_colors": false,   (a look with a light ground in its dark version)
//                   "background_art": false, "steamgriddb_key": "", "home_pictures": "wide",   (background_art.h; "square", "": not chosen)
//                   "home_name_side": "character",   (or "letters")
//                   "home_figure": "",   (a character who stands on Home, by id: "street")
//                   "art_questions": true,    (false: of pictures that tie the first is used, unasked)
//                   "home_last_game": true,   (false: the row on Home ends before that character)
//                   "home_look_figure": true, (false: in a character's look nobody stands on Home)
//                   "focus_glint": "ring_light",   (kFocusGlintKeys; true/false of earlier builds read as ring_light/off)
//                   "introduced": ["background-art", "video-preset"],   (the setup guide's steps shown)
//                   "shown_choices": { "video-preset": ["low", "balanced"] } },   (and their choices)
//     "diagnostics": { "logs": false, "detailed_logging": false, "immediate_logs": false },
//     "performance": { "block_list": false, "async_shaders": true, "fast_gpu": false,
//                      "unsafe_cpu": false, "unsafe_dma": false, "reactive_flushing": true,
//                      "skip_invalidation": false, "gpu_clock": "boost", "swap_file": true },
//                      ("gpu_clock": "normal", "boost", "overclock" or "fixed")
//     "game_files": "/mnt/ext1/eden",
//     "memory": { "fresh_start": "after_game" },   ("off", "after_game" or "always": fresh_start.h; by hand)
//     "library": { "last_game": "Game [id].nsp", "recent": ["Game [id].nsp"] },
//     "games": { "0100000000010000": { "console_mode": "handheld", "renderer": "opengl",
//                                      "resolution": "0.75x", "upscaling_filter": "fsr",
//                                      "anti_aliasing": "smaa", "anisotropy": "16x",
//                                      "refresh_rate": "120", "fps_overlay": false,
//                                      "frame_gen": true,
//                                      "frame_gen_target": "120",
//                                      "volume": 80, "mute": false, "vibration": false,
//                                      "language": "ja", "mapping": { "a": "cross" },
//                                      "controller": "handheld",
//                                      "mods": false,
//                                      "mods_off": ["A mod's folder name"],
//                                      "cheats_on": ["A mod's folder name#A cheat's name"],
//                                      "performance": { "fast_gpu": true } } }
//   }
//
// Missing or mistyped values read as their defaults. Writes replace the file atomically. The
// text files of earlier versions (settings.txt, last-game.txt, recent-games.txt, assets-dir.txt,
// game-<title>-mode.txt) are read once into the JSON file and left in place.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cinttypes>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include "background_art.h"
#include "button_mapping.h"
#include "hud.h"
#include "storage_paths.h"
#include "multiplayer.h"
#include "update_check/update_check.h"

// 1 in a build that has the project's art server (art_server.h; CMakeLists.txt sets it): art needs no key of the player's.
#ifndef EDEN_HAS_ART_SERVER
#define EDEN_HAS_ART_SERVER 0
#endif

namespace Eden {
enum class GraphicsBackend { OpenGL, Vulkan };
inline const char* BackendName(GraphicsBackend backend) {
    return backend == GraphicsBackend::OpenGL ? "OpenGL" : "Vulkan";
}
// Settings > Video: the internal rendering resolution (a scale of the game's own 720p handheld
// or 1080p docked output) and the filter that scales the result to the TV output. 3x and 4x draw
// nine and sixteen times the game's own pixels: they need the graphics memory for it. The file
// keeps the key, not the place in the list: 1.25x (Eden's Res5_4X, 900p/1350p) went in between
// 1x and 1.5x without changing what any saved value means.
inline constexpr const char* kResolutionKeys[] = {"0.5x", "0.75x", "1x", "1.25x", "1.5x", "2x", "3x", "4x"};
inline constexpr const char* kResolutionLabels[] = {"0.5x (faster, softer)", "0.75x (faster)", "1x (native)",
                                                    "1.25x (a little sharper)", "1.5x (sharper)",
                                                    "2x (sharpest)", "3x (slower)", "4x (slowest)"};
// Each resolution's scale as Eden applies it (common/settings.cpp, TranslateResolutionInfo):
// up / 2^shift, so 1.25x is 5 / 4. What the presets and the measured recommendation work from.
inline constexpr int kResolutionUp[] = {1, 3, 1, 5, 3, 2, 3, 4};
inline constexpr int kResolutionShift[] = {1, 2, 0, 2, 1, 0, 0, 0};
static_assert(std::size(kResolutionUp) == std::size(kResolutionKeys) &&
              std::size(kResolutionShift) == std::size(kResolutionKeys));
inline constexpr double ResolutionScale(int index) {
    return index < 0 || index >= int(std::size(kResolutionKeys)) ? 1.0 :
        double(kResolutionUp[index]) / double(1 << kResolutionShift[index]);
}
static_assert(std::size(kResolutionLabels) == std::size(kResolutionKeys));
inline constexpr int kNativeResolution = 2;
// New filters are appended: a saved index keeps its meaning.
inline constexpr const char* kUpscalingFilterKeys[] = {"bilinear", "fsr", "bicubic", "nearest", "fsr3"};
inline constexpr const char* kUpscalingFilterLabels[] = {"Bilinear", "AMD FSR", "Bicubic", "Nearest", "AMD FSR 3"};
static_assert(std::size(kUpscalingFilterLabels) == std::size(kUpscalingFilterKeys));
// Settings > Video: the refresh rate of the output while a game runs. 120 Hz is asked of the
// display (display_refresh.h); one that cannot show it stays at 60 Hz.
inline constexpr const char* kRefreshKeys[] = {"60", "120"};
// How a game's rumble is played (RumbleFeel, pad_haptics.h).
inline constexpr const char* kRumbleFeelKeys[] = {"faithful", "stronger"};
// The launcher's own rumble (pe/audio/cue_feel.hpp, FeelStrength).
inline constexpr const char* kMenuRumbleKeys[] = {"off", "light", "normal", "strong"};
inline constexpr int kRefreshHz[] = {60, 120};
// Settings > Video: the anti-aliasing Eden puts on a game's picture, its texture filtering, and how
// much FSR sharpens (Eden's own settings: anti_aliasing, max_anisotropy, fsr_sharpening_slider).
inline constexpr const char* kAntiAliasingKeys[] = {"off", "fxaa", "smaa"};
inline constexpr const char* kAnisotropyKeys[] = {"auto", "2x", "4x", "8x", "16x"};
inline constexpr int kFsrSharpnessMax = 100;  // percent, in steps of 10

// Lossless Scaling frame generation (Vulkan only): the multiplier is how many frames the driver
// makes out of each one the game draws, and the target is the rate it aims for instead. Eden
// ignores the multiplier once a target rate is set (FrameGenMaxGenerations in settings.cpp lets
// the pacer add up to its own maximum then), so "auto" passes 0 and leaves the ratio in charge.
// The target's limits are Eden's own: 0 to 240 Hz.
inline constexpr const char* kFrameGenTargetKeys[] = {"60", "90", "120"}; // (120 is the most the console puts out)
inline constexpr int kFrameGenTargetHz[] = {60, 90, 120};
static_assert(std::size(kFrameGenTargetKeys) == std::size(kFrameGenTargetHz));
// What makes the frames: Eglantine's own FSR 3 frame generation, Lossless Scaling's (it needs
// the user's own Lossless.dll), or MihawkGen's neural network (Eglantine/externals/mihawkgen).
// Eglantine's default is MihawkGen, on: it needs nothing from the user and no game data (it
// works from the presented colour alone).
inline constexpr int kFrameGenTypeMihawk = 2;
inline constexpr const char* kFrameGenTypeKeys[] = {"fsr3", "lsfg", "mihawk"};
inline constexpr const char* kFrameGenTypeLabels[] = {"AMD FSR 3", "Lossless Scaling", "MihawkGen"};
static_assert(std::size(kFrameGenTypeLabels) == std::size(kFrameGenTypeKeys));
// Settings > Video: the size of the picture the app puts out, for the menu and for a game (its
// frame after the upscaling filter). The console scales it to what the TV shows.
inline constexpr const char* kOutputKeys[] = {"1080p", "1440p", "2160p"};
inline constexpr int kOutputWidth[] = {1920, 2560, 3840};
inline constexpr int kOutputHeight[] = {1080, 1440, 2160};
// Settings > Video: the FPS overlay's size and the corner of the picture it stands in, in the
// launcher's order (hud.h, kHudSizes and kHudCorners). Its fields are saved as their bits
// (hud.h, kHudField*), which ProsperoEden's launcher saves under the same name.
inline constexpr const char* kHudSizeKeys[] = {"regular", "medium", "large"};
inline constexpr const char* kHudCornerKeys[] = {"top_left", "top_right", "bottom_left", "bottom_right"};
// Settings > Appearance > Focus glint (pe/ui/motion.hpp FocusGlint, in its order).
// Settings > Appearance > Game pictures on Home, in the order of pe::ui::Preferences::home_pictures.
inline constexpr const char* kHomePictureKeys[] = {"square", "wide"};
inline constexpr const char* kHomeNameSideKeys[] = {"character", "letters"}; // (Game name on Home: Preferences::home_name_side)
inline constexpr const char* kFocusGlintKeys[] = {"ring_light", "ring", "off"};
static_assert(std::size(kHudSizeKeys) == kHudSizes && std::size(kHudCornerKeys) == kHudCorners);
// Settings > Language: the system language games see, in launcher order. Each entry maps to Eden's
// Settings::Language and to the Settings::Region consoles sold with that language have (indices in
// Eden's enum order; headless/main.cpp checks them). Eden's older "Chinese" and "Taiwanese" codes
// are left out: games use Chinese (Simplified) and Chinese (Traditional) instead.
inline constexpr const char* kLanguageKeys[] = {"en-US", "en-GB", "fr", "fr-CA", "de", "it", "es", "es-419", "pt",
                                                "pt-BR", "nl", "ru", "pl", "ja", "ko", "zh-Hans", "zh-Hant", "th"};
inline constexpr const char* kLanguageLabels[] = {"English (US)", "English (UK)", "French", "French (Canada)",
    "German", "Italian", "Spanish", "Spanish (Latin America)", "Portuguese", "Portuguese (Brazil)", "Dutch",
    "Russian", "Polish", "Japanese", "Korean", "Chinese (Simplified)", "Chinese (Traditional)", "Thai"};
inline constexpr int kLanguageSettings[] = {1, 12, 2, 13, 3, 4, 5, 14, 9, 17, 8, 10, 18, 0, 7, 15, 16, 19};
inline constexpr int kLanguageRegions[] = {1, 2, 2, 1, 2, 2, 2, 1, 2, 1, 2, 2, 2, 0, 5, 4, 6, 1};
static_assert(std::size(kLanguageLabels) == std::size(kLanguageKeys) &&
              std::size(kLanguageSettings) == std::size(kLanguageKeys) &&
              std::size(kLanguageRegions) == std::size(kLanguageKeys));
// The launcher theme a new install uses.
inline constexpr const char* kDefaultLauncherTheme = "slate";

// A theme or accent id as the settings file keeps it: short, lowercase letters, digits and '-'.
inline bool ValidLauncherId(std::string_view id) {
    if (id.size() > 32) return false;
    for (const char c : id)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
    return true;
}

struct Preferences {
    bool hud = true;
    int volume = 100;
    bool mute = false;
    bool detailed_logging = false;
    GraphicsBackend backend = GraphicsBackend::Vulkan;
    int resolution = kNativeResolution;  // index into kResolutionKeys
    int upscaling_filter = 0;            // index into kUpscalingFilterKeys
    int refresh = 0;                     // index into kRefreshKeys
    int output = 0;                      // index into kOutputKeys
    bool frame_gen = false;              // frame generation (Vulkan only): the setup guide asks
    int frame_gen_type = kFrameGenTypeMihawk;  // index into kFrameGenTypeKeys (2 is MihawkGen)
    int frame_gen_target = 0;            // index into kFrameGenTargetKeys (0 is "60")
    bool vibration = true;
    int vibration_strength = 100;        // percent of what a game asks for: 25, 50, 75 or 100
    int rumble_feel = 0;                 // index into kRumbleFeelKeys
    int menu_rumble = 2;                 // index into kMenuRumbleKeys
    int language = 0;                    // index into kLanguageKeys (English (US), Eden's default)
    bool achievements = true;            // followed at all (achievements/achievements.h)
    bool achievement_popup = true;       // a pop-up over the game when one is earned
    bool achievement_sound = true;       // and its sound
    bool achievement_groups = false;     // the page of all games shows a game's saves as one entry
    bool achievement_sharing = true;     // those not confirmed yet are sent, without a name, to be counted (achievements/sharing.h)
    int menu_volume = 70;                // the launcher's own sounds, 0 (off) to 100
    bool large_text = false;             // Settings > Accessibility: the launcher's look
    bool high_contrast = false;
    bool reduce_motion = false;
    // Settings > Accessibility: the launcher's theme and its accent preset, by id
    // (pe/ui/theme.cpp). "" is the theme's own accent; an id this build has not shows the default.
    std::string theme = kDefaultLauncherTheme;
    std::string accent;
    // Settings > Appearance > App background, by id (pe/ui/tokens.hpp kBackgrounds); an id this
    // build has not shows the first.
    std::string background = "tree-house";
    // Settings > Appearance > Look (launcher theme.hpp looks()): "" is Classic; an id this build has not
    // shows as that.
    std::string surfaces;
    // Settings > Appearance > Darker colors: a look with a light ground in its dark version.
    bool darker_colors = false;
    // Settings > Accessibility > Focus motion: how the launcher's highlight moves, by id
    // (pe/ui/motion.cpp). "" is the default (Glide); an id this build has not moves in the default.
    std::string focus_motion;
    // Settings > Audio > Interface sounds: the launcher's sound set, by id ("classic", "soft";
    // frontend.cpp). "" is the default (Soft); an id this build has not plays the default.
    std::string interface_sounds;
    ButtonMapping mapping = kDefaultMapping;  // Settings > Controls > Button mapping
    int controller = -1;                 // a game's own Controller type (kControllerKeys); -1: automatic
    bool immediate_logs = false;         // Settings > Diagnostics: log lines written as they come
    // Settings > Video: the FPS overlay's look. Last, so the lists that fill the fields above in
    // order keep their meaning.
    int hud_fields = static_cast<int>(kHudFieldDefault);  // what the overlay shows (hud.h, kHudField*)
    int hud_size = 0;                    // index into kHudSizeKeys: 1x, 1.5x, 2x
    int hud_corner = 0;                  // index into kHudCornerKeys: top left first
    int anti_aliasing = 0;  // index into kAntiAliasingKeys
    int anisotropy = 0;     // index into kAnisotropyKeys
    int fsr_sharpness = 30; // percent, 0 to kFsrSharpnessMax in steps of 10
    // Settings > Video: AMD FSR 3.1 (the FidelityFX SDK's upscaler, vk_fsr3_upscaler.cpp) in place of
    // a game's own upscaler where Eglantine has the game's motion and depth (an adventure game).
    bool amd_fsr31 = true;
    // Settings > Diagnostics > Logs: whether the app writes its log files at all (logs_switch.h;
    // EDEN_LOGS in env.txt wins). Off for players: the writes cost games frames.
    bool logs = false;
    // Settings > Accessibility: download each game's wide art for Home (background_art.h), and the
    // player's own SteamGridDB API key (its heroes are then the backgrounds).
    bool background_art = EDEN_HAS_ART_SERVER;
    std::string art_key;
    // Settings > Appearance > Game pictures on Home: an index into kHomePictureKeys; -1 (""): never chosen.
    int home_pictures = -1;
    int home_name_side = 0; // Settings > Appearance > Game name on Home: an index into kHomeNameSideKeys
    // The character whose figure stands on Home (art/characters/<id>/figure.glb); empty: nobody. And whether the row of
    // games may reach in front of it.
    std::string home_figure;
    bool home_last_game = true;
    bool art_questions = true;
    bool home_look_figure = true;
    // Settings > Appearance > Focus glint: the focused game's frame (pe/ui/motion.hpp FocusGlint),
    // an index into kFocusGlintKeys.
    int focus_glint = 0;
    // Settings > Audio: the launcher's music (eglantineps5/frontend.cpp, pe/audio/music.hpp): the
    // menus' (every page but Home) and Home's. Each: "" all three of the app's pieces for that
    // place (the default), one or two of them by id ("cylinders", "cylinders+hi-tech-settings"),
    // or another choice; "none" silence (MusicId). Menu music was a switch in earlier builds: false
    // reads as "none", true as the default.
    // Their volume, 0 (off) to 100.
    std::string menu_music;
    std::string home_music;
    int music_volume = 60;
    int sound_output = 0;  // Settings > Audio > Sound output: index into kSoundOutputKeys (surround.h)
    // The launcher's setup guide (pe/ui/setup.cpp): the ids of the steps the player has been shown,
    // so a later version shows only the steps it adds. new_install: the file held no launcher
    // preferences when read (nothing saved them yet); it is not saved itself.
    std::vector<std::string> introduced;
    // The choices each of those was shown with, step id -> ids (pe/ui/setup_choices.hpp).
    std::map<std::string, std::vector<std::string>> shown_choices;
    bool new_install = false;
};

// Settings > Audio > Sound output, in the order of Surround::Mode (surround.h).
inline constexpr const char* kSoundOutputKeys[] = {"auto", "stereo", "surround"};

// Settings > Audio > Home music and Menu music: each list's rows, by id. The first kMusicPieces
// are the app's own pieces, of which any may be ticked (a mask, bit per row); the rest are each a
// choice alone. Nothing ticked and no choice alone is silence, stored as "none".
inline constexpr const char* kHomeMusicKeys[] = {"happy-dance", "rhythm-garden", "hi-tech-smile",
                                                 "ps5", "ps5-setup", "file"};
inline constexpr const char* kMenuMusicKeys[] = {"cylinders", "up-in-the-sky", "hi-tech-settings",
                                                 "ps5"};
inline constexpr int kMusicPieces = 3;
inline constexpr int kAllMusicPieces = (1 << kMusicPieces) - 1;
// The stored id of `pieces` ticked, or with none ticked of the row `choice`: "" for all three,
// else the ticked ids in the list's order with '+' between; "none" when `choice` is no row alone.
template <std::size_t N>
std::string MusicId(const char* const (&keys)[N], int pieces, int choice) {
    pieces &= kAllMusicPieces;
    if (pieces == kAllMusicPieces) return {};
    std::string id;
    for (int i = 0; i < kMusicPieces; ++i)
        if (pieces & (1 << i)) id += (id.empty() ? "" : "+") + std::string{keys[i]};
    if (id.empty()) id = choice >= kMusicPieces && choice < int(N) ? keys[choice] : "none";
    return id;
}
// The reverse (choice 0 when pieces are ticked, or for silence); false, and both untouched, for
// anything MusicId does not write.
template <std::size_t N>
bool ParseMusic(const char* const (&keys)[N], std::string_view id, int& pieces, int& choice) {
    for (int mask = 1; mask <= kAllMusicPieces; ++mask)
        if (id == MusicId(keys, mask, 0)) {
            pieces = mask;
            choice = 0;
            return true;
        }
    if (id == "none") {
        pieces = 0;
        choice = 0;
        return true;
    }
    for (int i = kMusicPieces; i < int(N); ++i)
        if (id == keys[i]) {
            pieces = 0;
            choice = i;
            return true;
        }
    return false;
}
inline bool ValidHomeMusic(std::string_view id) {
    int pieces = 0, choice = 0;
    return ParseMusic(kHomeMusicKeys, id, pieces, choice);
}
inline bool ValidMenuMusic(std::string_view id) {
    int pieces = 0, choice = 0;
    return ParseMusic(kMenuMusicKeys, id, pieces, choice);
}
// The most setup guide steps kept (an id is a word or two: the list stays small).
inline constexpr std::size_t kMaxIntroduced = 64;

inline int KeyIndex(const std::string& value, const char* const* keys, int count, int fallback) {
    for (int i = 0; i < count; ++i)
        if (value == keys[i]) return i;
    return fallback;
}

// A game file's name: an NSP, XCI or NUP, a game folder (".dir"), or a name without any dot: a
// package whose name lost its extension, which the Library lists only when its first bytes are an
// NSP's or an XCI's (package_kind.h).
inline bool ValidRomFilename(std::string_view name) {
    if (name.empty() || name.size() > 255) return false;
    for (unsigned char c : name)
        if (c < 32 || c == 127 || c == '/' || c == '\\') return false;
    if (name.find('.') == std::string_view::npos) return true;
    if (name.size() < 5) return false;
    std::string extension(name.substr(name.size() - 4));
    for (char& c : extension) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return extension == ".nsp" || extension == ".xci" || extension == ".nup" || extension == ".dir";
}

inline std::string SettingsFile() { return ConfigFile("eglantineps5.json"); }

namespace Settings {
using Json = nlohmann::json;

inline std::string Folder(const std::string& file) {
    const auto slash = file.find_last_of('/');
    return slash == std::string::npos ? std::string{"."} : file.substr(0, slash);
}

// The whole file, or empty when it cannot be read completely.
inline bool ReadFile(const std::string& path, std::string& text) {
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    text.clear();
    char buffer[4096];
    for (std::size_t count; (count = std::fread(buffer, 1, sizeof(buffer), file)) > 0;) text.append(buffer, count);
    const bool ok = !std::ferror(file);
    std::fclose(file);
    return ok;
}

inline bool WriteFile(const std::string& path, std::string_view contents) {
    const std::string temporary = path + ".tmp";
    FILE* file = std::fopen(temporary.c_str(), "wb");
    if (!file) return false;
    bool ok = std::fwrite(contents.data(), 1, contents.size(), file) == contents.size();
    if (std::fflush(file) != 0) ok = false;
    if (ok && fsync(fileno(file)) != 0) ok = false; // on the disk before it takes the old one's place: a power cut left a short file
    if (std::fclose(file) != 0) ok = false;
    if (ok && std::rename(temporary.c_str(), path.c_str()) == 0) return true;
    std::remove(temporary.c_str());
    return false;
}

// The whole file, every profile's part included: for the code that keeps the profiles (profiles.h).
// A settings file that is there but can't be read (too many open files, a failing disk) is not an empty one: nothing is written over it.
inline std::atomic<bool> unreadable{false};
inline bool WriteWhole(const Json& document, const std::string& file) {
    if (unreadable.load()) return false;
    return WriteFile(file, document.dump(2, ' ', false, Json::error_handler_t::replace) + "\n");
}

inline std::string TitleKey(uint64_t title_id) {
    char key[17];
    std::snprintf(key, sizeof(key), "%016" PRIX64, title_id);
    return key;
}

// The earlier text files, when they are still in the settings folder.
inline Json Legacy(const std::string& folder) {
    Json document = Json::object();
    std::string text;
    if (ReadFile(folder + "/settings.txt", text)) {
        int version, hud, volume, mute, logging, backend = 1;
        char extra;
        std::istringstream input(text);
        if ((input >> version >> hud >> volume >> mute >> logging) &&
            (version == 1 || (version == 2 && (input >> backend))) && !(input >> extra) &&
            (backend == 0 || backend == 1) && (hud == 0 || hud == 1) && volume >= 0 && volume <= 100 &&
            (mute == 0 || mute == 1) && (logging == 0 || logging == 1)) {
            document["video"] = {{"renderer", backend ? "vulkan" : "opengl"}, {"fps_overlay", hud != 0}};
            document["audio"] = {{"volume", volume}, {"mute", mute != 0}};
            document["diagnostics"] = {{"detailed_logging", logging != 0}};
        }
    }
    if (ReadFile(folder + "/last-game.txt", text) && ValidRomFilename(text))
        document["library"]["last_game"] = text;
    if (ReadFile(folder + "/recent-games.txt", text)) {
        Json recent = Json::array();
        std::istringstream lines(text);
        for (std::string line; std::getline(lines, line) && recent.size() < 4;)
            if (ValidRomFilename(line)) recent.push_back(line);
        if (!recent.empty()) document["library"]["recent"] = recent;
    }
    if (ReadFile(folder + "/assets-dir.txt", text)) {
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
        if (ValidAssetsDir(text)) document["game_files"] = text;
    }
    return document;
}

// The whole settings file; the first read after an update builds it from the earlier text files.
// "<file>.bak" is the file as it was at the app's last start, for one that is damaged or can't be read.
inline Json LoadWhole(const std::string& file) {
    std::string text;
    bool read = ReadFile(file, text);
    const bool there = read || access(file.c_str(), F_OK) == 0;
    for (int again = 0; there && !read && again < 5; ++again) {
        usleep(60'000);
        read = ReadFile(file, text);
    }
    if (there) {
        Json document = read ? Json::parse(text, nullptr, false) : Json();
        if (document.is_object()) {
            unreadable = false;
            static std::atomic<bool> kept{false};
            if (!kept.exchange(true)) (void)WriteFile(file + ".bak", text);
            return document;
        }
        std::string before;
        Json earlier = ReadFile(file + ".bak", before) ? Json::parse(before, nullptr, false) : Json();
        unreadable = !read;
        return earlier.is_object() ? earlier : Json::object();
    }
    Json document = Legacy(Folder(file));
    if (!document.empty()) {
        document["version"] = 1;
        (void)WriteWhole(document, file);
    }
    return document;
}

// Every profile has its own settings (profiles.h): the ones under Settings, each game's own, and
// the recently played games. The profile that was there before profiles could be chosen keeps
// them where they always were, at the top of the file; every other profile has the same layout
// under "profile_settings"/<its ID>. What belongs to the console and not to a person stays at the
// top for everyone: the game files folder and the profiles themselves.
inline constexpr const char* kSharedKeys[] = {"version", "game_files", "profiles", "profile_settings", "mod_games", "app"};

// Where the chosen profile's settings are in the whole file; empty for the top of the file.
inline std::string ProfileAt(const Json& whole) {
    const Json::json_pointer current("/profiles/current"), first("/profiles/first");
    if (!whole.contains(current) || !whole.at(current).is_string()) return {};
    const std::string key = whole.at(current).get<std::string>();
    const std::string owner = whole.contains(first) && whole.at(first).is_string() ?
        whole.at(first).get<std::string>() : std::string{};
    const bool own = key.size() == 32 && key != owner &&
        std::all_of(key.begin(), key.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
    return own ? "/profile_settings/" + key : std::string{};
}

// What holds for the app whoever plays:
//   "app": { "ask_player": { "not_at_start": false, "not_from_tile": false }, "home_picture": { "id": "" },
//            "update_channel": "beta" }                                    (or "stable")
// (Kept as what somebody switched off: earlier versions wrote "at_start" and "from_tile" as false for everyone,
// chosen or not, so those are not read.)
struct AppWide {
    bool ask_app = true, ask_tile = true;    // who is playing is asked first, with two users or more (player_start.h)
    std::string home_picture;                // the PS5 home screen's: the App background somebody chose last
    int update_channel = UPDATE_CHECK_DEFAULT_CHANNEL;  // update_check/update_check.h
};
inline AppWide LoadAppWide(const std::string& file) {
    const Json whole = LoadWhole(file);
    const auto on = [&](const char* at) {
        const Json::json_pointer pointer(at);
        return whole.contains(pointer) && whole.at(pointer).is_boolean() && whole.at(pointer).get<bool>();
    };
    const Json::json_pointer picture("/app/home_picture/id");
    const Json::json_pointer channel("/app/update_channel");
    const std::string named = whole.contains(channel) && whole.at(channel).is_string() ?
        whole.at(channel).get<std::string>() : std::string{};
    return {!on("/app/ask_player/not_at_start"), !on("/app/ask_player/not_from_tile"),
            whole.contains(picture) && whole.at(picture).is_string() ? whole.at(picture).get<std::string>() : std::string{},
            named == "stable" ? UPDATE_CHANNEL_STABLE : named == "beta" ? UPDATE_CHANNEL_BETA : UPDATE_CHECK_DEFAULT_CHANNEL};
}
inline bool SaveAppWide(const AppWide& value, const std::string& file) {
    Json whole = LoadWhole(file);
    const Json app = {{"ask_player", {{"not_at_start", !value.ask_app}, {"not_from_tile", !value.ask_tile}}},
                      {"home_picture", {{"id", value.home_picture}}},
                      {"update_channel", value.update_channel == UPDATE_CHANNEL_STABLE ? "stable" : "beta"}};
    if (whole.contains("app") && whole["app"] == app) return true;
    whole["version"] = 1;
    whole["app"] = app;
    return WriteWhole(whole, file);
}
// The home screen's picture after a change (or a look at it): `playing` is the player's App background, `chosen`
// that they chose it just now. The picture in `value` is brought up to date.
inline std::string HomePicture(AppWide& value, const std::string& playing, bool chosen) {
    // (An earlier version showed a character look's picture there: the App background takes its place.)
    if (chosen || value.home_picture.empty() || value.home_picture.starts_with("look-")) value.home_picture = playing;
    return value.home_picture;
}

// The ID of the profile that is playing, for what it keeps in a file of its own; empty for the first
// one, whose files are where they were before there were profiles.
inline std::string OwnProfile(const std::string& file) {
    const std::string at = ProfileAt(LoadWhole(file));
    return at.empty() ? at : at.substr(at.rfind('/') + 1);
}

// The settings of the profile that is playing, as one document: what every reader and writer of
// settings below works on. For the first profile that is the file itself.
inline Json Load(const std::string& file) {
    Json whole = LoadWhole(file);
    const std::string at = ProfileAt(whole);
    if (at.empty()) return whole;
    const Json::json_pointer pointer(at);
    Json view = whole.contains(pointer) && whole.at(pointer).is_object() ? whole.at(pointer) : Json::object();
    for (const char* key : kSharedKeys)
        if (whole.contains(key)) view[key] = whole[key];
    return view;
}

// Writes the playing profile's settings back into the file, and with them what is shared.
inline bool Write(const Json& document, const std::string& file) {
    Json whole = LoadWhole(file);
    const std::string at = ProfileAt(whole);
    if (at.empty()) {
        // The first profile's settings are the top of the file: the other profiles' parts, which
        // this document may be older than, are kept as the file has them.
        Json next = document;
        if (whole.contains("profile_settings")) next["profile_settings"] = whole["profile_settings"];
        if (whole.contains("app")) next["app"] = whole["app"];  // (SaveAppWide)
        return WriteWhole(next, file);
    }
    Json own = document;
    for (const char* key : kSharedKeys) own.erase(key);
    whole[Json::json_pointer(at)] = std::move(own);
    whole["version"] = 1;
    // The game files folder is the console's: a profile that changes it changes it for everyone.
    if (document.contains("game_files")) whole["game_files"] = document["game_files"];
    // So are the games of the mods that name none (LoadModGames).
    if (document.contains("mod_games")) whole["mod_games"] = document["mod_games"];
    else whole.erase("mod_games");
    return WriteWhole(whole, file);
}

// A button mapping as the file names it: the default with the buttons it names (button_mapping.h).
// One that names a DualSense button twice, or none it knows, is the fallback.
inline ButtonMapping Mapping(const Json& document, const Json::json_pointer& at, const ButtonMapping& fallback) {
    if (!document.contains(at) || !document.at(at).is_object()) return fallback;
    ButtonMapping result = kDefaultMapping;
    for (const auto& [name, value] : document.at(at).items()) {
        const int game = KeyIndex(name, kGameButtonKeys, kGameButtons, -1);
        const int pad = value.is_string() ? KeyIndex(value.get<std::string>(), kPadButtonKeys, kPadButtons, -1) : -1;
        if (game < 0 || pad < 0) return fallback;
        result[game] = pad;
    }
    return ValidMapping(result) ? result : fallback;
}
// What differs from the default, by name.
inline Json MappingJson(const ButtonMapping& mapping) {
    Json result = Json::object();
    for (int game = 0; game < kGameButtons; ++game)
        if (mapping[game] != kDefaultMapping[game]) result[kGameButtonKeys[game]] = kPadButtonKeys[mapping[game]];
    return result;
}

inline bool Bool(const Json& document, const Json::json_pointer& at, bool fallback) {
    return document.contains(at) && document.at(at).is_boolean() ? document.at(at).get<bool>() : fallback;
}
inline int Int(const Json& document, const Json::json_pointer& at, int fallback) {
    return document.contains(at) && document.at(at).is_number_integer() ? document.at(at).get<int>() : fallback;
}
inline std::string String(const Json& document, const Json::json_pointer& at) {
    return document.contains(at) && document.at(at).is_string() ? document.at(at).get<std::string>() : std::string{};
}
} // namespace Settings

inline Preferences LoadPreferences(const std::string& file = SettingsFile()) {
    using Settings::Json;
    const Json document = Settings::Load(file);
    Preferences result;
    result.hud = Settings::Bool(document, Json::json_pointer("/video/fps_overlay"), result.hud);
    // A file from before there was a choice names none of these: the overlay then shows what it
    // showed, with the free memory.
    const int hud_fields = Settings::Int(document, Json::json_pointer("/video/fps_overlay_fields"), result.hud_fields);
    if (ValidHudFields(hud_fields)) result.hud_fields = hud_fields;
    // One from before the heat fields has them switched on once: what is saved from here on is the player's.
    if (kHeatByDefault && !document.contains(Json::json_pointer("/video/fps_overlay_heat")))
        result.hud_fields |= static_cast<int>(kHudFieldHeat);
    result.hud_size = KeyIndex(Settings::String(document, Json::json_pointer("/video/fps_overlay_size")),
                               kHudSizeKeys, int(std::size(kHudSizeKeys)), result.hud_size);
    result.hud_corner = KeyIndex(Settings::String(document, Json::json_pointer("/video/fps_overlay_corner")),
                                 kHudCornerKeys, int(std::size(kHudCornerKeys)), result.hud_corner);
    result.backend = Settings::String(document, Json::json_pointer("/video/renderer")) == "opengl" ?
        GraphicsBackend::OpenGL : GraphicsBackend::Vulkan;
    const int volume = Settings::Int(document, Json::json_pointer("/audio/volume"), result.volume);
    if (volume >= 0 && volume <= 100) result.volume = volume;
    result.mute = Settings::Bool(document, Json::json_pointer("/audio/mute"), result.mute);
    result.achievements = Settings::Bool(document, Json::json_pointer("/achievements/on"), result.achievements);
    result.achievement_popup = Settings::Bool(document, Json::json_pointer("/achievements/popup"), result.achievement_popup);
    result.achievement_sound = Settings::Bool(document, Json::json_pointer("/achievements/sound"), result.achievement_sound);
    result.achievement_groups = Settings::Bool(document, Json::json_pointer("/achievements/group_versions"), result.achievement_groups);
    result.achievement_sharing = Settings::Bool(document, Json::json_pointer("/achievements/sharing"), result.achievement_sharing);
    const int menu_volume = Settings::Int(document, Json::json_pointer("/audio/menu_volume"), result.menu_volume);
    if (menu_volume >= 0 && menu_volume <= 100) result.menu_volume = menu_volume;
    // A switch in earlier builds, an id now; anything else is the default.
    const Json::json_pointer menu_music("/audio/menu_music");
    if (!Settings::Bool(document, menu_music, true))
        result.menu_music = "none";
    else if (const std::string menu = Settings::String(document, menu_music); ValidMenuMusic(menu))
        result.menu_music = menu;
    if (const std::string home = Settings::String(document, Json::json_pointer("/audio/home_music")); ValidHomeMusic(home))
        result.home_music = home;
    const int music_volume = Settings::Int(document, Json::json_pointer("/audio/music_volume"), result.music_volume);
    if (music_volume >= 0 && music_volume <= 100) result.music_volume = music_volume;
    result.sound_output = KeyIndex(Settings::String(document, Json::json_pointer("/audio/sound_output")),
                                   kSoundOutputKeys, int(std::size(kSoundOutputKeys)), result.sound_output);
    result.detailed_logging = Settings::Bool(document, Json::json_pointer("/diagnostics/detailed_logging"),
                                             result.detailed_logging);
    result.immediate_logs = Settings::Bool(document, Json::json_pointer("/diagnostics/immediate_logs"),
                                           result.immediate_logs);
    result.logs = Settings::Bool(document, Json::json_pointer("/diagnostics/logs"), result.logs);
    result.resolution = KeyIndex(Settings::String(document, Json::json_pointer("/video/resolution")),
                                 kResolutionKeys, int(std::size(kResolutionKeys)), result.resolution);
    result.upscaling_filter = KeyIndex(Settings::String(document, Json::json_pointer("/video/upscaling_filter")),
                                       kUpscalingFilterKeys, int(std::size(kUpscalingFilterKeys)),
                                       result.upscaling_filter);
    result.refresh = KeyIndex(Settings::String(document, Json::json_pointer("/video/refresh_rate")),
                              kRefreshKeys, int(std::size(kRefreshKeys)), result.refresh);
    result.output = KeyIndex(Settings::String(document, Json::json_pointer("/video/output_resolution")),
                             kOutputKeys, int(std::size(kOutputKeys)), result.output);
    result.frame_gen = Settings::Bool(document, Json::json_pointer("/video/frame_gen"), result.frame_gen);
    result.anti_aliasing = KeyIndex(Settings::String(document, Json::json_pointer("/video/anti_aliasing")),
                                    kAntiAliasingKeys, int(std::size(kAntiAliasingKeys)), result.anti_aliasing);
    result.anisotropy = KeyIndex(Settings::String(document, Json::json_pointer("/video/anisotropy")),
                                 kAnisotropyKeys, int(std::size(kAnisotropyKeys)), result.anisotropy);
    result.fsr_sharpness = std::clamp(
        Settings::Int(document, Json::json_pointer("/video/fsr_sharpness"), result.fsr_sharpness), 0,
        kFsrSharpnessMax) / 10 * 10;
    result.amd_fsr31 = Settings::Bool(document, Json::json_pointer("/video/amd_fsr31"), result.amd_fsr31);
    result.frame_gen_type = KeyIndex(Settings::String(document, Json::json_pointer("/video/frame_gen_type")),
                                     kFrameGenTypeKeys, int(std::size(kFrameGenTypeKeys)), result.frame_gen_type);
    result.frame_gen_target = KeyIndex(
        Settings::String(document, Json::json_pointer("/video/frame_gen_target")), kFrameGenTargetKeys,
        int(std::size(kFrameGenTargetKeys)), result.frame_gen_target);
    // A file saved before MihawkGen became the default (no "frame_gen_default" in it) holds the
    // old defaults, off and AMD FSR 3, whether or not anyone chose them: it gets MihawkGen,
    // once (the next save writes the mark). A user's own Lossless Scaling is kept.
    if (!document.contains(Json::json_pointer("/video/frame_gen_default")) &&
        result.frame_gen_type != 1) {
        result.frame_gen_type = kFrameGenTypeMihawk;
    }
    result.vibration = Settings::Bool(document, Json::json_pointer("/controls/vibration"), result.vibration);
    // A strength between the steps reads as the step below it; out of range as the nearest end.
    result.vibration_strength = std::clamp(
        Settings::Int(document, Json::json_pointer("/controls/vibration_strength"), result.vibration_strength), 25,
        100) / 25 * 25;
    result.rumble_feel = KeyIndex(Settings::String(document, Json::json_pointer("/controls/rumble_feel")),
                                  kRumbleFeelKeys, int(std::size(kRumbleFeelKeys)), result.rumble_feel);
    result.menu_rumble = KeyIndex(Settings::String(document, Json::json_pointer("/controls/menu_rumble")),
                                  kMenuRumbleKeys, int(std::size(kMenuRumbleKeys)), result.menu_rumble);
    result.language = KeyIndex(Settings::String(document, Json::json_pointer("/system/language")),
                               kLanguageKeys, int(std::size(kLanguageKeys)), result.language);
    result.large_text = Settings::Bool(document, Json::json_pointer("/accessibility/large_text"), false);
    result.high_contrast = Settings::Bool(document, Json::json_pointer("/accessibility/high_contrast"), false);
    result.reduce_motion = Settings::Bool(document, Json::json_pointer("/accessibility/reduce_motion"), false);
    result.mapping = Settings::Mapping(document, Json::json_pointer("/controls/mapping"), kDefaultMapping);
    const std::string theme = Settings::String(document, Json::json_pointer("/launcher/theme"));
    if (!theme.empty() && ValidLauncherId(theme)) result.theme = theme;
    const std::string accent = Settings::String(document, Json::json_pointer("/launcher/accent"));
    if (ValidLauncherId(accent)) result.accent = accent;
    const std::string focus_motion = Settings::String(document, Json::json_pointer("/launcher/focus_motion"));
    if (ValidLauncherId(focus_motion)) result.focus_motion = focus_motion;
    result.background_art = Settings::Bool(document, Json::json_pointer("/launcher/background_art"), EDEN_HAS_ART_SERVER);
    const std::string art_key = Settings::String(document, Json::json_pointer("/launcher/steamgriddb_key"));
    if (BackgroundArt::ValidKey(art_key)) result.art_key = art_key;
    const std::string sounds = Settings::String(document, Json::json_pointer("/launcher/interface_sounds"));
    if (ValidLauncherId(sounds)) result.interface_sounds = sounds;
    const std::string background = Settings::String(document, Json::json_pointer("/launcher/background"));
    if (!background.empty() && ValidLauncherId(background)) result.background = background;
    const std::string surfaces = Settings::String(document, Json::json_pointer("/launcher/surfaces"));
    if (ValidLauncherId(surfaces)) result.surfaces = surfaces;
    result.darker_colors = Settings::Bool(document, Json::json_pointer("/launcher/darker_colors"), false);
    result.home_pictures = KeyIndex(Settings::String(document, Json::json_pointer("/launcher/home_pictures")), kHomePictureKeys,
                                    int(std::size(kHomePictureKeys)), -1);
    result.home_name_side = KeyIndex(Settings::String(document, Json::json_pointer("/launcher/home_name_side")), kHomeNameSideKeys, 2, 0);
    const std::string figure = Settings::String(document, Json::json_pointer("/launcher/home_figure"));
    if (ValidLauncherId(figure)) result.home_figure = figure;
    result.art_questions = Settings::Bool(document, Json::json_pointer("/launcher/art_questions"), true);
    result.home_last_game = Settings::Bool(document, Json::json_pointer("/launcher/home_last_game"), true);
    result.home_look_figure = Settings::Bool(document, Json::json_pointer("/launcher/home_look_figure"), true);
    // Earlier builds stored a switch: on is the default (the ring and the light), off is off.
    const Json::json_pointer glint("/launcher/focus_glint");
    if (document.contains(glint) && document.at(glint).is_boolean())
        result.focus_glint = document.at(glint).get<bool>() ? 0 : 2;
    else
        result.focus_glint = KeyIndex(Settings::String(document, glint), kFocusGlintKeys,
                                      int(std::size(kFocusGlintKeys)), 0);
    result.new_install = !document.contains(Json::json_pointer("/launcher"));
    const Json::json_pointer introduced("/launcher/introduced");
    if (document.contains(introduced) && document.at(introduced).is_array())
        for (const Json& id : document.at(introduced)) {
            if (result.introduced.size() >= kMaxIntroduced) break;
            if (!id.is_string()) continue;
            const std::string name = id.get<std::string>();
            if (!name.empty() && ValidLauncherId(name) &&
                std::find(result.introduced.begin(), result.introduced.end(), name) == result.introduced.end())
                result.introduced.push_back(name);
        }
    const Json::json_pointer shown("/launcher/shown_choices");
    if (document.contains(shown) && document.at(shown).is_object())
        for (const auto& [step, ids] : document.at(shown).items()) {
            if (result.shown_choices.size() >= kMaxIntroduced) break;
            if (step.empty() || !ValidLauncherId(step) || !ids.is_array()) continue;
            std::vector<std::string>& list = result.shown_choices[step];
            for (const Json& id : ids) {
                if (list.size() >= kMaxIntroduced) break;
                if (!id.is_string()) continue;
                const std::string name = id.get<std::string>();
                if (!name.empty() && ValidLauncherId(name) && std::find(list.begin(), list.end(), name) == list.end())
                    list.push_back(name);
            }
        }
    return result;
}

inline bool SavePreferences(const Preferences& value, const std::string& file = SettingsFile()) {
    if (value.volume < 0 || value.volume > 100 || value.menu_volume < 0 || value.menu_volume > 100 ||
        value.music_volume < 0 || value.music_volume > 100 || !ValidHomeMusic(value.home_music) || !ValidMenuMusic(value.menu_music) ||
        value.sound_output < 0 || value.sound_output >= int(std::size(kSoundOutputKeys)) ||
        (value.backend != GraphicsBackend::OpenGL && value.backend != GraphicsBackend::Vulkan) ||
        value.resolution < 0 || value.resolution >= int(std::size(kResolutionKeys)) ||
        value.upscaling_filter < 0 || value.upscaling_filter >= int(std::size(kUpscalingFilterKeys)) ||
        value.refresh < 0 || value.refresh >= int(std::size(kRefreshKeys)) ||
        value.output < 0 || value.output >= int(std::size(kOutputKeys)) ||
        value.frame_gen_type < 0 || value.frame_gen_type >= int(std::size(kFrameGenTypeKeys)) ||
        value.language < 0 || value.language >= int(std::size(kLanguageKeys)) ||
        !ValidHudFields(value.hud_fields) || value.hud_size < 0 || value.hud_size >= kHudSizes ||
        value.hud_corner < 0 || value.hud_corner >= kHudCorners ||
        value.vibration_strength < 25 || value.vibration_strength > 100 || value.vibration_strength % 25 != 0 ||
        value.rumble_feel < 0 || value.rumble_feel >= int(std::size(kRumbleFeelKeys)) ||
        value.menu_rumble < 0 || value.menu_rumble >= int(std::size(kMenuRumbleKeys)) ||
        !ValidMapping(value.mapping) || value.theme.empty() || !ValidLauncherId(value.theme) ||
        !ValidLauncherId(value.accent) || !ValidLauncherId(value.focus_motion) ||
        !BackgroundArt::ValidKey(value.art_key) ||
        !ValidLauncherId(value.interface_sounds) || !ValidLauncherId(value.background) ||
        !ValidLauncherId(value.surfaces) || !ValidLauncherId(value.home_figure) ||
        value.introduced.size() > kMaxIntroduced ||
        !std::all_of(value.introduced.begin(), value.introduced.end(),
                     [](const std::string& id) { return !id.empty() && ValidLauncherId(id); })) return false;
    for (const auto& [step, ids] : value.shown_choices) {
        const auto valid = [](const std::string& id) { return !id.empty() && ValidLauncherId(id); };
        if (value.shown_choices.size() > kMaxIntroduced || ids.size() > kMaxIntroduced || !valid(step) ||
            !std::all_of(ids.begin(), ids.end(), valid)) return false;
    }
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    document["video"]["renderer"] = value.backend == GraphicsBackend::Vulkan ? "vulkan" : "opengl";
    document["video"]["fps_overlay"] = value.hud;
    document["video"]["fps_overlay_fields"] = value.hud_fields;
    document["video"]["fps_overlay_heat"] = true; // (its heat fields are the player's own: LoadPreferences)
    document["video"]["fps_overlay_size"] = kHudSizeKeys[value.hud_size];
    document["video"]["fps_overlay_corner"] = kHudCornerKeys[value.hud_corner];
    document["video"]["resolution"] = kResolutionKeys[value.resolution];
    document["video"]["upscaling_filter"] = kUpscalingFilterKeys[value.upscaling_filter];
    document["video"]["refresh_rate"] = kRefreshKeys[value.refresh];
    document["video"]["output_resolution"] = kOutputKeys[value.output];
    document["video"]["frame_gen"] = value.frame_gen;
    document["video"]["anti_aliasing"] = kAntiAliasingKeys[std::clamp(value.anti_aliasing, 0, int(std::size(kAntiAliasingKeys)) - 1)];
    document["video"]["anisotropy"] = kAnisotropyKeys[std::clamp(value.anisotropy, 0, int(std::size(kAnisotropyKeys)) - 1)];
    document["video"]["fsr_sharpness"] = std::clamp(value.fsr_sharpness, 0, kFsrSharpnessMax);
    document["video"]["amd_fsr31"] = value.amd_fsr31;
    document["video"]["frame_gen_type"] = kFrameGenTypeKeys[value.frame_gen_type];
    document["video"]["frame_gen_target"] = kFrameGenTargetKeys[value.frame_gen_target];
    document["video"]["frame_gen_default"] = kFrameGenTypeKeys[kFrameGenTypeMihawk];
    document["achievements"]["on"] = value.achievements;
    document["achievements"]["popup"] = value.achievement_popup;
    document["achievements"]["sound"] = value.achievement_sound;
    document["achievements"]["group_versions"] = value.achievement_groups;
    document["achievements"]["sharing"] = value.achievement_sharing;
    document["audio"]["volume"] = value.volume;
    document["audio"]["mute"] = value.mute;
    document["audio"]["menu_volume"] = value.menu_volume;
    document["audio"]["menu_music"] = value.menu_music;
    document["audio"]["home_music"] = value.home_music;
    document["audio"]["music_volume"] = value.music_volume;
    document["audio"]["sound_output"] = kSoundOutputKeys[value.sound_output];
    document["controls"]["vibration"] = value.vibration;
    document["controls"]["vibration_strength"] = value.vibration_strength;
    document["controls"]["rumble_feel"] = kRumbleFeelKeys[value.rumble_feel];
    document["controls"]["menu_rumble"] = kMenuRumbleKeys[value.menu_rumble];
    if (value.mapping == kDefaultMapping) document["controls"].erase("mapping");
    else document["controls"]["mapping"] = Settings::MappingJson(value.mapping);
    document["system"]["language"] = kLanguageKeys[value.language];
    document["diagnostics"]["detailed_logging"] = value.detailed_logging;
    document["diagnostics"]["immediate_logs"] = value.immediate_logs;
    document["diagnostics"]["logs"] = value.logs;
    document["accessibility"]["large_text"] = value.large_text;
    document["accessibility"]["high_contrast"] = value.high_contrast;
    document["accessibility"]["reduce_motion"] = value.reduce_motion;
    document["launcher"]["theme"] = value.theme;
    document["launcher"]["accent"] = value.accent;
    document["launcher"]["focus_motion"] = value.focus_motion;
    document["launcher"]["background_art"] = value.background_art;
    document["launcher"]["steamgriddb_key"] = value.art_key;
    document["launcher"]["interface_sounds"] = value.interface_sounds;
    document["launcher"]["background"] = value.background;
    document["launcher"]["surfaces"] = value.surfaces;
    document["launcher"]["darker_colors"] = value.darker_colors;
    document["launcher"]["home_pictures"] =
        value.home_pictures < 0 ? "" : kHomePictureKeys[std::min(value.home_pictures, int(std::size(kHomePictureKeys)) - 1)];
    document["launcher"]["home_name_side"] = kHomeNameSideKeys[std::clamp(value.home_name_side, 0, 1)];
    document["launcher"]["home_figure"] = value.home_figure;
    document["launcher"]["home_last_game"] = value.home_last_game;
    document["launcher"]["art_questions"] = value.art_questions;
    document["launcher"]["home_look_figure"] = value.home_look_figure;
    document["launcher"]["focus_glint"] =
        kFocusGlintKeys[std::clamp(value.focus_glint, 0, int(std::size(kFocusGlintKeys)) - 1)];
    document["launcher"]["introduced"] = value.introduced;
    document["launcher"]["shown_choices"] = value.shown_choices.empty() ? Settings::Json::object()
                                                                       : Settings::Json(value.shown_choices);
    return Settings::Write(document, file);
}

// Games run docked unless the player saved "Handheld" for that title in the launcher.
inline bool LoadGameDocked(uint64_t title_id, const std::string& file = SettingsFile()) {
    if (!title_id) return true;
    using Settings::Json;
    const Json document = Settings::Load(file);
    const Json::json_pointer at("/games/" + Settings::TitleKey(title_id) + "/console_mode");
    if (document.contains(at)) return Settings::String(document, at) != "handheld";
    // A mode saved by an earlier version, in its own file.
    char name[48];
    std::snprintf(name, sizeof(name), "/game-%016llx-mode.txt", static_cast<unsigned long long>(title_id));
    std::string text;
    return !(Settings::ReadFile(Settings::Folder(file) + name, text) && text == "1 handheld\n");
}

inline bool SaveGameDocked(uint64_t title_id, bool docked, const std::string& file = SettingsFile()) {
    if (!title_id) return false;
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    document["games"][Settings::TitleKey(title_id)]["console_mode"] = docked ? "docked" : "handheld";
    return Settings::Write(document, file);
}

// The Performance switches by name, in the order of PerformanceSettings and of the launcher.
inline constexpr const char* kPerformanceKeys[] = {"block_list", "async_shaders", "fast_gpu", "unsafe_cpu",
                                                   "unsafe_dma", "reactive_flushing", "skip_invalidation"};
inline constexpr int kPerformanceSwitches = int(std::size(kPerformanceKeys));

// Library > Game settings: what one game does differently from Settings. Each value is -1 (absent
// from the file) while the game follows Settings; switches are 0 off, 1 on.
struct GameSettings {
    int renderer = -1;          // 0 OpenGL, 1 Vulkan
    int resolution = -1;        // index into kResolutionKeys
    int upscaling_filter = -1;  // index into kUpscalingFilterKeys
    int refresh = -1;           // index into kRefreshKeys
    int hud = -1;               // FPS overlay
    int frame_gen = -1;         // frame generation (Vulkan only)
    int frame_gen_type = -1;    // index into kFrameGenTypeKeys
    int frame_gen_target = -1;  // index into kFrameGenTargetKeys
    int volume = -1;            // game volume, 0 to 100
    int mute = -1;
    int vibration = -1;
    int language = -1;          // index into kLanguageKeys
    int controller = -1;        // index into kControllerKeys
    bool own_mapping = false;   // the game has a button mapping of its own: mapping
    ButtonMapping mapping = kDefaultMapping;
    std::array<int, kPerformanceSwitches> performance{-1, -1, -1, -1, -1, -1, -1};  // kPerformanceKeys
    int64_t rng_seed = -1;      // 0 to 4294967295, or -1: no seed (load_address.h)
    // Library > Game settings > Video: the game's own anti-aliasing and texture filtering (and,
    // with the resolution and the filter, what its video preset sets: video_presets.h). Last, so
    // the lists that fill the fields above in order keep their meaning.
    int anti_aliasing = -1;     // index into kAntiAliasingKeys
    int anisotropy = -1;        // index into kAnisotropyKeys
};
// The seed a typed text names: digits and nothing else, 0 to 4294967295. -1 for any other text.
inline int64_t RngSeedFromText(std::string_view text) {
    if (text.empty() || text.size() > 10) return -1;
    uint64_t seed = 0;
    for (const char digit : text) {
        if (digit < '0' || digit > '9') return -1;
        seed = seed * 10 + static_cast<uint64_t>(digit - '0');
    }
    return seed <= 0xffffffffULL ? static_cast<int64_t>(seed) : -1;
}
inline constexpr const char* kRendererKeys[] = {"opengl", "vulkan"};
// Library > Game settings > Controls > Controller type: the controller every player of the game
// gets (the handheld: player 1 only). Without one a game gets what it takes, a Pro Controller
// first (controller_applet.h).
inline constexpr const char* kControllerKeys[] = {"pro", "handheld", "dual_joycons", "left_joycon", "right_joycon"};

inline GameSettings LoadGameSettings(uint64_t title_id, const std::string& file = SettingsFile()) {
    GameSettings result;
    if (!title_id) return result;
    using Settings::Json;
    const Json document = Settings::Load(file);
    const std::string base = "/games/" + Settings::TitleKey(title_id);
    const auto key = [&](const char* name) { return Settings::String(document, Json::json_pointer(base + "/" + name)); };
    result.renderer = KeyIndex(key("renderer"), kRendererKeys, int(std::size(kRendererKeys)), -1);
    result.resolution = KeyIndex(key("resolution"), kResolutionKeys, int(std::size(kResolutionKeys)), -1);
    result.upscaling_filter = KeyIndex(key("upscaling_filter"), kUpscalingFilterKeys,
                                       int(std::size(kUpscalingFilterKeys)), -1);
    result.anti_aliasing = KeyIndex(key("anti_aliasing"), kAntiAliasingKeys, int(std::size(kAntiAliasingKeys)), -1);
    result.anisotropy = KeyIndex(key("anisotropy"), kAnisotropyKeys, int(std::size(kAnisotropyKeys)), -1);
    result.refresh = KeyIndex(key("refresh_rate"), kRefreshKeys, int(std::size(kRefreshKeys)), -1);
    result.frame_gen_type = KeyIndex(key("frame_gen_type"), kFrameGenTypeKeys,
                                     int(std::size(kFrameGenTypeKeys)), -1);
    result.frame_gen_target = KeyIndex(key("frame_gen_target"), kFrameGenTargetKeys,
                                       int(std::size(kFrameGenTargetKeys)), -1);
    result.language = KeyIndex(key("language"), kLanguageKeys, int(std::size(kLanguageKeys)), -1);
    result.controller = KeyIndex(key("controller"), kControllerKeys, int(std::size(kControllerKeys)), -1);
    const auto flag = [&](const std::string& path) {
        const Json::json_pointer at(base + path);
        return document.contains(at) && document.at(at).is_boolean() ? int(document.at(at).get<bool>()) : -1;
    };
    result.hud = flag("/fps_overlay");
    result.frame_gen = flag("/frame_gen");
    result.mute = flag("/mute");
    result.vibration = flag("/vibration");
    for (int i = 0; i < kPerformanceSwitches; ++i)
        result.performance[i] = flag(std::string("/performance/") + kPerformanceKeys[i]);
    const int volume = Settings::Int(document, Json::json_pointer(base + "/volume"), -1);
    result.volume = volume >= 0 && volume <= 100 ? volume : -1;
    const Json::json_pointer seed_at(base + "/rng_seed");
    if (document.contains(seed_at) && (document.at(seed_at).is_number_integer() ||
                                       document.at(seed_at).is_number_unsigned())) {
        const auto& seed_value = document.at(seed_at);
        const auto seed = seed_value.is_number_unsigned() ? seed_value.get<uint64_t>() :
                                                             static_cast<uint64_t>(seed_value.get<int64_t>());
        result.rng_seed = seed <= 0xffffffffULL ? static_cast<int64_t>(seed) : -1;
    }
    const Json::json_pointer mapping(base + "/mapping");
    result.own_mapping = document.contains(mapping);
    if (result.own_mapping) result.mapping = Settings::Mapping(document, mapping, kDefaultMapping);
    return result;
}

inline bool SaveGameSettings(uint64_t title_id, const GameSettings& value, const std::string& file = SettingsFile()) {
    const auto flag_ok = [](int flag) { return flag >= -1 && flag <= 1; };
    if (!title_id || value.renderer >= int(std::size(kRendererKeys)) ||
        value.resolution >= int(std::size(kResolutionKeys)) ||
        value.upscaling_filter >= int(std::size(kUpscalingFilterKeys)) ||
        value.anti_aliasing >= int(std::size(kAntiAliasingKeys)) ||
        value.anisotropy >= int(std::size(kAnisotropyKeys)) ||
        value.refresh >= int(std::size(kRefreshKeys)) || value.language >= int(std::size(kLanguageKeys)) ||
        value.controller >= int(std::size(kControllerKeys)) ||
        value.frame_gen_type >= int(std::size(kFrameGenTypeKeys)) ||
        value.frame_gen_target >= int(std::size(kFrameGenTargetKeys)) ||
        value.volume > 100 || value.rng_seed < -1 || value.rng_seed > 0xffffffffLL ||
        !flag_ok(value.hud) || !flag_ok(value.frame_gen) || !flag_ok(value.mute) ||
        !flag_ok(value.vibration) ||
        !std::all_of(value.performance.begin(), value.performance.end(), flag_ok) ||
        (value.own_mapping && !ValidMapping(value.mapping))) return false;
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    auto& game = document["games"][Settings::TitleKey(title_id)];
    if (!game.is_object()) game = Settings::Json::object();
    const auto store = [&](const char* name, int index, const char* const* keys) {
        if (index < 0) game.erase(name);
        else game[name] = keys[index];
    };
    store("renderer", value.renderer, kRendererKeys);
    store("resolution", value.resolution, kResolutionKeys);
    store("upscaling_filter", value.upscaling_filter, kUpscalingFilterKeys);
    store("anti_aliasing", value.anti_aliasing, kAntiAliasingKeys);
    store("anisotropy", value.anisotropy, kAnisotropyKeys);
    store("refresh_rate", value.refresh, kRefreshKeys);
    store("frame_gen_type", value.frame_gen_type, kFrameGenTypeKeys);
    store("frame_gen_target", value.frame_gen_target, kFrameGenTargetKeys);
    store("language", value.language, kLanguageKeys);
    store("controller", value.controller, kControllerKeys);
    const auto flag = [](Settings::Json& owner, const char* name, int value) {
        if (value < 0) owner.erase(name);
        else owner[name] = value == 1;
    };
    flag(game, "fps_overlay", value.hud);
    flag(game, "frame_gen", value.frame_gen);
    flag(game, "mute", value.mute);
    flag(game, "vibration", value.vibration);
    if (value.volume < 0) game.erase("volume");
    else game["volume"] = value.volume;
    if (value.rng_seed < 0) game.erase("rng_seed");
    else game["rng_seed"] = value.rng_seed;
    if (value.own_mapping) game["mapping"] = Settings::MappingJson(value.mapping);
    else game.erase("mapping");
    auto& performance = game["performance"];
    if (!performance.is_object()) performance = Settings::Json::object();
    for (int i = 0; i < kPerformanceSwitches; ++i) flag(performance, kPerformanceKeys[i], value.performance[i]);
    if (performance.empty()) game.erase("performance");
    return Settings::Write(document, file);
}

// The settings a session of a game uses: Settings, with what the game does differently.
inline Preferences PreferencesFor(uint64_t title_id, const std::string& file = SettingsFile()) {
    Preferences result = LoadPreferences(file);
    if (!title_id) return result;
    const GameSettings game = LoadGameSettings(title_id, file);
    if (game.renderer >= 0) result.backend = game.renderer == 0 ? GraphicsBackend::OpenGL : GraphicsBackend::Vulkan;
    if (game.resolution >= 0) result.resolution = game.resolution;
    if (game.upscaling_filter >= 0) result.upscaling_filter = game.upscaling_filter;
    if (game.anti_aliasing >= 0) result.anti_aliasing = game.anti_aliasing;
    if (game.anisotropy >= 0) result.anisotropy = game.anisotropy;
    if (game.refresh >= 0) result.refresh = game.refresh;
    if (game.hud >= 0) result.hud = game.hud == 1;
    if (game.frame_gen >= 0) result.frame_gen = game.frame_gen == 1;
    if (game.frame_gen_type >= 0) result.frame_gen_type = game.frame_gen_type;
    if (game.frame_gen_target >= 0) result.frame_gen_target = game.frame_gen_target;
    if (game.volume >= 0) result.volume = game.volume;
    if (game.mute >= 0) result.mute = game.mute == 1;
    if (game.vibration >= 0) result.vibration = game.vibration == 1;
    if (game.language >= 0) result.language = game.language;
    if (game.own_mapping) result.mapping = game.mapping;
    result.controller = game.controller;
    return result;
}

// The game the running session belongs to (0 at the launcher): what the audio and the renderer
// read their game's settings for.
inline std::atomic<uint64_t> session_title{0};

// Speed against accuracy, for every game ("performance") and for one ("games/<title>/performance",
// whose values go before the general ones, one value at a time). Settings > Performance has
// a switch for each general value, and Library > Game settings > Performance one for each of a
// game's own.
struct PerformanceSettings {
    bool block_list = false;     // compile the blocks of earlier sessions ahead (jit_list.h)
    bool async_shaders = true;   // draw before a new shader is ready: no pause, things missing meanwhile
    bool fast_gpu = false;       // Eden's lowest GPU accuracy
    bool unsafe_cpu = false;     // dynarmic's inexact floating-point shortcuts
    bool unsafe_dma = false;     // Eden's unsafe DMA accuracy
    bool reactive_flushing = true;   // Eden's reactive flushing: off is faster, some effects break
    bool skip_invalidation = false;  // Eden's skip_cpu_inner_invalidation: fewer cache invalidations
};

inline PerformanceSettings LoadPerformance(uint64_t title_id, const std::string& file = SettingsFile()) {
    using Settings::Json;
    const Json document = Settings::Load(file);
    PerformanceSettings result;
    const auto read = [&](const std::string& base) {
        const auto value = [&](const char* name, bool& out) {
            out = Settings::Bool(document, Json::json_pointer(base + "/performance/" + name), out);
        };
        value("block_list", result.block_list);
        value("async_shaders", result.async_shaders);
        value("fast_gpu", result.fast_gpu);
        value("unsafe_cpu", result.unsafe_cpu);
        value("unsafe_dma", result.unsafe_dma);
        value("reactive_flushing", result.reactive_flushing);
        value("skip_invalidation", result.skip_invalidation);
    };
    read("");
    // A second-generation title (program ids 0400...) starts from the core's own defaults for its games:
    // the fast GPU fences (gpu_accuracy Low) and no reactive flushing, without which the core's
    // split GPU thread stays off and every fence waits for the host GPU. The game's own values
    // (Triangle in the Library) still win below.
    if ((title_id >> 56) == 0x04) {
        result.fast_gpu = true;
        result.reactive_flushing = false;
    }
    // An adventure game: dynarmic's inexact floating point by default, +2.5-3% FPS standing and
    // +5% over a 25-minute roam with nothing seen wrong. Its Library switch still turns it off.
    if (title_id == 0x0400486024DEC000ULL) result.unsafe_cpu = true;
    if (title_id) read("/games/" + Settings::TitleKey(title_id));
    return result;
}

// Title 0 saves the general values.
inline bool SavePerformance(uint64_t title_id, const PerformanceSettings& value,
                            const std::string& file = SettingsFile()) {
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    auto& owner = title_id ? document["games"][Settings::TitleKey(title_id)] : document;
    if (!owner.is_object()) owner = Settings::Json::object();
    // "gpu_clock" and "swap_file" have no switch in the launcher: values set by hand stay
    // (LoadGpuClock, LoadSwapFile).
    const std::string gpu_clock = Settings::String(owner, Settings::Json::json_pointer("/performance/gpu_clock"));
    const Settings::Json::json_pointer swap_at("/performance/swap_file");
    const bool has_swap = owner.contains(swap_at) && owner.at(swap_at).is_boolean();
    const bool swap_file = has_swap && owner.at(swap_at).get<bool>();
    owner["performance"] = {{"block_list", value.block_list}, {"async_shaders", value.async_shaders},
                            {"fast_gpu", value.fast_gpu}, {"unsafe_cpu", value.unsafe_cpu},
                            {"unsafe_dma", value.unsafe_dma}, {"reactive_flushing", value.reactive_flushing},
                            {"skip_invalidation", value.skip_invalidation}};
    if (!gpu_clock.empty()) owner["performance"]["gpu_clock"] = gpu_clock;
    if (has_swap) owner["performance"]["swap_file"] = swap_file;
    return Settings::Write(document, file);
}

// Memory and speed fixes (the author's measurements, the author's measurements), for every
// game: "fixes" in the settings file, each on unless it says false. Settings > Performance has a
// switch for each; main.cpp turns a fix off through its environment switch before a game starts,
// and the fixes read those once, so a change applies from the next start of the app.
struct FixSettings {
    bool heap_scratch = true;   // the shader compiler's memory in arenas of its own (EDEN_HEAP_SCRATCH)
    bool gpu_zero_skip = true;  // GPU zeroes over untouched game memory not written (EDEN_GPU_ZERO_SKIP)
    bool free_hooks = true;     // memory the game frees through its SDK given back (EDEN_FREE_HOOKS)
    bool asset_store = false;   // the game's copy of GPU data to storage, once (EDEN_ASSET_STORE=1; off: a store that only grows)
    bool guest_cores = true;    // guest cores 4 and 5 on CPUs of their own (EDEN_GUEST_CORES_OWN)
    bool texture_cache = true;  // ASTC re-compressed once on the console and kept (EDEN_TEXTURE_CACHE)
    bool direct_renderer = true; // the NVN direct renderer for every game that can run on it (EDEN_NX2_NVN_DIRECT;
                                 // main.cpp also opens the 64-bit fastmem window it needs)
};
inline constexpr const char* kFixKeys[] = {"heap_scratch", "gpu_zero_skip", "free_hooks",
                                           "asset_store", "guest_cores", "texture_cache", "direct_renderer"};
inline constexpr const char* kFixEnvironment[] = {"EDEN_HEAP_SCRATCH", "EDEN_GPU_ZERO_SKIP", "EDEN_FREE_HOOKS",
                                                  "EDEN_ASSET_STORE", "EDEN_GUEST_CORES_OWN", "EDEN_TEXTURE_CACHE",
                                                  "EDEN_NX2_NVN_DIRECT"};
inline bool* FixSwitch(FixSettings& fixes, int index) {
    bool* const switches[] = {&fixes.heap_scratch, &fixes.gpu_zero_skip, &fixes.free_hooks,
                              &fixes.asset_store,  &fixes.guest_cores,   &fixes.texture_cache,
                              &fixes.direct_renderer};
    return switches[index];
}
inline FixSettings LoadFixes(const std::string& file = SettingsFile()) {
    const Settings::Json document = Settings::Load(file);
    FixSettings result;
    for (int i = 0; i < int(std::size(kFixKeys)); ++i) {
        bool& value = *FixSwitch(result, i);
        value = Settings::Bool(document, Settings::Json::json_pointer(std::string("/fixes/") + kFixKeys[i]), value);
    }
    return result;
}
inline bool SaveFixes(FixSettings value, const std::string& file = SettingsFile()) {
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    for (int i = 0; i < int(std::size(kFixKeys)); ++i) document["fixes"][kFixKeys[i]] = *FixSwitch(value, i);
    return Settings::Write(document, file);
}

// A fresh process after every game (fresh_start.h): "memory/fresh_start" in the settings file, set by
// hand: "off", "after_game" (the default) or "always"; true and false, 0 to 2 are read too. Empty
// when the file does not say. EDEN_FRESH_START (env.txt) decides before it.
inline std::string LoadFreshStart(const std::string& file = SettingsFile()) {
    const Settings::Json document = Settings::LoadWhole(file); // the console's, at the top of the file for every profile
    const Settings::Json::json_pointer at("/memory/fresh_start");
    if (!document.is_object() || !document.contains(at)) return {};
    const Settings::Json& value = document.at(at);
    if (value.is_boolean()) return value.get<bool>() ? "1" : "0";
    if (value.is_number_integer()) return std::to_string(value.get<long long>());
    return value.is_string() ? value.get<std::string>() : std::string{};
}

// The swap store for a game's memory (src/guest_memory_service.inc, docs/GUEST-MEMORY-SWAP.md):
// "performance/swap_file", on unless the settings file says false. For every game: it is the
// console's storage that it writes to.
inline bool LoadSwapFile(const std::string& file = SettingsFile()) {
    return Settings::Bool(Settings::Load(file), Settings::Json::json_pointer("/performance/swap_file"), true);
}

// "launcher/sensitive_mods", off until the player turns it on (the
// setup guide asks, Settings has them): mods with content ratings listed in the mods browser.
inline bool LoadShowSensitiveMods(const std::string& file = SettingsFile()) {
    return Settings::Bool(Settings::Load(file), Settings::Json::json_pointer("/launcher/sensitive_mods"), false);
}
inline bool SaveLauncherSwitch(const char* key, bool on, const std::string& file) {
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    if (!document["launcher"].is_object()) document["launcher"] = Settings::Json::object();
    document["launcher"][key] = on;
    return Settings::Write(document, file);
}
inline bool SaveShowSensitiveMods(bool on, const std::string& file = SettingsFile()) {
    return SaveLauncherSwitch("sensitive_mods", on, file);
}

// "launcher/compress_new_mods", off until the player turns it on: mods are compressed once installed (mods_pack.h).
inline bool LoadCompressNewMods(const std::string& file = SettingsFile()) {
    return Settings::Bool(Settings::Load(file), Settings::Json::json_pointer("/launcher/compress_new_mods"), false);
}
inline bool SaveCompressNewMods(bool on, const std::string& file = SettingsFile()) {
    return SaveLauncherSwitch("compress_new_mods", on, file);
}

// "launcher/check_files", on unless the player turned it off: games and mods are looked at for damage (file_checker.h).
inline bool LoadCheckFiles(const std::string& file = SettingsFile()) {
    return Settings::Bool(Settings::Load(file), Settings::Json::json_pointer("/launcher/check_files"), true);
}
inline bool SaveCheckFiles(bool on, const std::string& file = SettingsFile()) { return SaveLauncherSwitch("check_files", on, file); }

// How fast the GPU looks to a game: Eden's GPU clock, "normal", "boost" or "overclock", and the
// port's "fixed". A second-generation game reads the GPU's time for a frame 4 times shorter with boost (the
// core's default), 16 times with overclock and 256 times with fixed. Games that choose their render
// resolution by that time keep the highest one for as long as the frame seems to fit: with fixed,
// through frames of seconds.
//
// a racing game gets fixed unless the file says otherwise. With boost, any frame that came late
// made it change its render resolution, then again every frame: each size has render targets of
// its own, the texture cache made 25,000 images in 600 frames instead of 3,000, graphics memory
// went from 4.5 GB to 6-7 GB within seconds, and the pool the game's own memory shares with it ran
// out (docs/GUEST-MEMORY-SWAP.md). Overclock holds the resolution through frames of up to about
// 270 ms, which was enough for a race but not for a session: 9 of 9 five-minute runs were fine,
// and 6 of 7 longer ones ended after 8 to 17 minutes, two of them seconds after a frame that had
// waited 300 ms for memory. With fixed a 30-minute session ran through frames of up to 11 s.
//
// "performance/gpu_clock" sets it for every game, "games/<title>/performance/gpu_clock" for one.
// Empty when nothing is set: the core's default then stays.
inline constexpr uint64_t kFixedClockGame = 0x0400c3f00006e000ull;
inline std::string LoadGpuClock(uint64_t title_id, const std::string& file = SettingsFile()) {
    using Settings::Json;
    const Json document = Settings::Load(file);
    const auto valid = [](const std::string& value) {
        return value == "normal" || value == "boost" || value == "overclock" || value == "fixed";
    };
    std::string clock = title_id == kFixedClockGame ? "fixed" : "";
    if (const std::string general = Settings::String(document, Json::json_pointer("/performance/gpu_clock")); valid(general))
        clock = general;
    if (title_id) {
        const std::string own = Settings::String(
            document, Json::json_pointer("/games/" + Settings::TitleKey(title_id) + "/performance/gpu_clock"));
        if (valid(own)) clock = own;
    }
    return clock;
}

// Library > Game settings > Mods: the names of the game's mods that are switched off (mods.h). A
// mod is on unless it is listed, so one added later is used without a visit to the launcher.
inline std::vector<std::string> LoadDisabledMods(uint64_t title_id, const std::string& file = SettingsFile()) {
    std::vector<std::string> names;
    if (!title_id) return names;
    using Settings::Json;
    const Json document = Settings::Load(file);
    const Json::json_pointer at("/games/" + Settings::TitleKey(title_id) + "/mods_off");
    if (!document.contains(at) || !document.at(at).is_array()) return names;
    for (const auto& entry : document.at(at))
        if (entry.is_string() && std::find(names.begin(), names.end(), entry.get<std::string>()) == names.end())
            names.push_back(entry.get<std::string>());
    return names;
}

inline bool SaveModEnabled(uint64_t title_id, std::string_view name, bool enabled,
                           const std::string& file = SettingsFile()) {
    if (!title_id || name.empty() || name.size() > 255) return false;
    auto names = LoadDisabledMods(title_id, file);
    names.erase(std::remove(names.begin(), names.end(), name), names.end());
    if (!enabled) names.emplace_back(name);
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    auto& game = document["games"][Settings::TitleKey(title_id)];
    if (!game.is_object()) game = Settings::Json::object();
    if (names.empty()) game.erase("mods_off");
    else game["mods_off"] = names;
    return Settings::Write(document, file);
}

// Library > Game settings > Mods, Works with: which of the game's updates a mod that names no build
// of the game's code (game files only) works with, by mod name (content_compat.h). Each is a list of
// "any", or update numbers in decimal ("0": the game without an update). A mod not listed has no
// version set.
inline std::map<std::string, std::vector<std::string>> LoadModWorksWith(uint64_t title_id,
                                                                        const std::string& file = SettingsFile()) {
    std::map<std::string, std::vector<std::string>> works;
    if (!title_id) return works;
    using Settings::Json;
    const Json document = Settings::Load(file);
    const Json::json_pointer at("/games/" + Settings::TitleKey(title_id) + "/mods_works_with");
    if (!document.contains(at) || !document.at(at).is_object()) return works;
    for (const auto& [name, list] : document.at(at).items()) {
        if (!list.is_array()) continue;
        std::vector<std::string>& tokens = works[name];
        for (const auto& entry : list)
            if (entry.is_string() && entry.get<std::string>().size() <= 16) tokens.push_back(entry.get<std::string>());
    }
    return works;
}

// Sets one mod's list; an empty one takes it away (its version is no longer set).
inline bool SaveModWorksWith(uint64_t title_id, std::string_view name, const std::vector<std::string>& tokens,
                             const std::string& file = SettingsFile()) {
    if (!title_id || name.empty() || name.size() > 255) return false;
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    auto& game = document["games"][Settings::TitleKey(title_id)];
    if (!game.is_object()) game = Settings::Json::object();
    auto& works = game["mods_works_with"];
    if (!works.is_object()) works = Settings::Json::object();
    if (tokens.empty()) works.erase(std::string(name));
    else works[std::string(name)] = tokens;
    if (works.empty()) game.erase("mods_works_with");
    return Settings::Write(document, file);
}

// The game of each mod in mods/ that names none (mods.h Layout::loose), by the mod's folder name:
// given by the player ("by": "player"), or matched by the launcher to the game whose build IDs its
// code patches name ("by": "build"; it follows the installed games). The files are the console's,
// so this is shared by every profile:
//   "mod_games": { "Kart Carnival Omega (KC8D)": { "title": "0100152000022000", "by": "build" } }
struct ModGame {
    uint64_t title_id = 0;
    bool by_player = false;
    bool operator==(const ModGame&) const = default;
};
inline std::map<std::string, ModGame> LoadModGames(const std::string& file = SettingsFile()) {
    std::map<std::string, ModGame> games;
    using Settings::Json;
    const Json document = Settings::Load(file);
    if (!document.contains("mod_games") || !document["mod_games"].is_object()) return games;
    for (const auto& [name, entry] : document["mod_games"].items()) {
        if (!entry.is_object() || !entry.contains("title") || !entry["title"].is_string()) continue;
        const std::string key = entry["title"].get<std::string>();
        if (key.size() != 16 || !std::all_of(key.begin(), key.end(), [](unsigned char c) { return std::isxdigit(c) != 0; }))
            continue;
        ModGame game;
        game.title_id = std::strtoull(key.c_str(), nullptr, 16);
        game.by_player = entry.contains("by") && entry["by"].is_string() && entry["by"].get<std::string>() == "player";
        if (game.title_id != 0 && !name.empty() && name.size() <= 255) games[name] = game;
    }
    return games;
}
inline bool SaveModGames(const std::map<std::string, ModGame>& games, const std::string& file = SettingsFile()) {
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    Settings::Json list = Settings::Json::object();
    for (const auto& [name, game] : games)
        if (game.title_id != 0)
            list[name] = {{"title", Settings::TitleKey(game.title_id)}, {"by", game.by_player ? "player" : "build"}};
    if (list.empty()) document.erase("mod_games");
    else document["mod_games"] = std::move(list);
    return Settings::Write(document, file);
}

// The Library's Mods switch: one switch for all of a game's mods, on unless the player turned it
// off ("mods": false). The mods' own switches (mods_off) keep their state behind it.
inline bool LoadModsEnabled(uint64_t title_id, const std::string& file = SettingsFile()) {
    if (!title_id) return true;
    using Settings::Json;
    return Settings::Bool(Settings::Load(file),
                          Json::json_pointer("/games/" + Settings::TitleKey(title_id) + "/mods"), true);
}

inline bool SaveModsEnabled(uint64_t title_id, bool enabled, const std::string& file = SettingsFile()) {
    if (!title_id) return false;
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    auto& game = document["games"][Settings::TitleKey(title_id)];
    if (!game.is_object()) game = Settings::Json::object();
    if (enabled) game.erase("mods");
    else game["mods"] = false;
    return Settings::Write(document, file);
}

// The cheats chosen for a game, each as "<mod>#<cheat>" (mods.h). A mod that lists several cheats
// has them chosen one by one, and none runs until it is chosen.
inline std::vector<std::string> LoadChosenCheats(uint64_t title_id, const std::string& file = SettingsFile()) {
    std::vector<std::string> ids;
    if (!title_id) return ids;
    using Settings::Json;
    const Json document = Settings::Load(file);
    const Json::json_pointer at("/games/" + Settings::TitleKey(title_id) + "/cheats_on");
    if (!document.contains(at) || !document.at(at).is_array()) return ids;
    for (const auto& entry : document.at(at))
        if (entry.is_string() && std::find(ids.begin(), ids.end(), entry.get<std::string>()) == ids.end())
            ids.push_back(entry.get<std::string>());
    return ids;
}

inline bool SaveChosenCheats(uint64_t title_id, const std::vector<std::string>& ids,
                             const std::string& file = SettingsFile()) {
    if (!title_id) return false;
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    auto& game = document["games"][Settings::TitleKey(title_id)];
    if (!game.is_object()) game = Settings::Json::object();
    if (ids.empty()) game.erase("cheats_on");
    else game["cheats_on"] = ids;
    return Settings::Write(document, file);
}

inline std::string LoadLastGame(const std::string& file = SettingsFile()) {
    const Settings::Json document = Settings::Load(file);
    const std::string name = Settings::String(document, Settings::Json::json_pointer("/library/last_game"));
    return ValidRomFilename(name) ? name : std::string{};
}

inline bool SaveLastGame(std::string_view name, const std::string& file = SettingsFile()) {
    if (!ValidRomFilename(name)) return false;
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    document["library"]["last_game"] = std::string(name);
    return Settings::Write(document, file);
}

inline std::vector<std::string> LoadRecentGames(const std::string& file = SettingsFile()) {
    using Settings::Json;
    const Json document = Settings::Load(file);
    const Json::json_pointer at("/library/recent");
    std::vector<std::string> recent;
    if (!document.contains(at) || !document.at(at).is_array()) return recent;
    for (const auto& entry : document.at(at)) {
        if (!entry.is_string()) continue;
        const std::string name = entry.get<std::string>();
        if (recent.size() < 4 && ValidRomFilename(name) && std::find(recent.begin(), recent.end(), name) == recent.end())
            recent.push_back(name);
    }
    return recent;
}

inline bool SaveRecentGame(std::string_view name, const std::string& file = SettingsFile()) {
    if (!ValidRomFilename(name)) return false;
    auto recent = LoadRecentGames(file);
    recent.erase(std::remove(recent.begin(), recent.end(), name), recent.end());
    recent.insert(recent.begin(), std::string(name));
    if (recent.size() > 4) recent.resize(4);
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    document["library"]["recent"] = recent;
    return Settings::Write(document, file);
}

// The last games under a file's new name.
inline void RenameRecentGame(std::string_view from, std::string_view to, const std::string& file = SettingsFile()) {
    if (LoadLastGame(file) == from) (void)SaveLastGame(to, file);
    std::vector<std::string> recent = LoadRecentGames(file);
    const auto old = std::find(recent.begin(), recent.end(), from);
    if (old == recent.end() || !ValidRomFilename(to)) return;
    if (std::find(recent.begin(), recent.end(), to) == recent.end()) *old = std::string(to);
    else recent.erase(old);
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    document["library"]["recent"] = recent;
    (void)Settings::Write(document, file);
}

// The saved game files folder, or empty when none is saved.
inline std::string LoadSavedAssetsDir(const std::string& file = SettingsFile()) {
    const std::string value = Settings::String(Settings::Load(file), Settings::Json::json_pointer("/game_files"));
    return ValidAssetsDir(value) ? value : std::string{};
}

inline bool SaveAssetsDir(std::string_view directory, const std::string& file = SettingsFile()) {
    if (!ValidAssetsDir(directory)) return false;
    Settings::Json document = Settings::Load(file);
    document["version"] = 1;
    document["game_files"] = std::string(directory);
    return Settings::Write(document, file);
}

inline Multiplayer::Connection LoadRoomConnection(const std::string& file = SettingsFile()) {
    const auto document = Settings::Load(file);
    Multiplayer::Connection result;
    result.host = Settings::String(document, Settings::Json::json_pointer("/multiplayer/host"));
    result.nickname = Settings::String(document, Settings::Json::json_pointer("/multiplayer/nickname"));
    result.password = Settings::String(document, Settings::Json::json_pointer("/multiplayer/password"));
    const int port = Settings::Int(document, Settings::Json::json_pointer("/multiplayer/port"), 24872);
    result.port = port > 0 && port <= 65535 ? port : 24872;
    if (result.host.size() > 253) result.host.clear();
    if (result.nickname.size() > 20) result.nickname.clear();
    if (result.password.size() > 128) result.password.clear();
    return result;
}

inline bool SaveRoomConnection(const Multiplayer::Connection& value,
                               const std::string& file = SettingsFile()) {
    if (value.password.size() > 128) return false;
    auto document = Settings::Load(file);
    document["multiplayer"] = {{"host", value.host}, {"port", value.port},
                               {"nickname", value.nickname}, {"password", value.password}};
    return Settings::Write(document, file);
}

inline int AudioVolume(const Preferences& value) {
    return value.mute ? 0 : 0x8000 * value.volume / 100;
}
} // namespace Eden
