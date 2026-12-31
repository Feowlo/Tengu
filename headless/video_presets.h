// SPDX-License-Identifier: GPL-3.0-or-later
// Video presets (Settings > Video > Preset, and a game's own in Library > Game settings > Video):
// Low, Balanced, High and Ultra, each a bundle of the video values that decide how much work the
// GPU has with a game: the internal resolution, the filter that scales it to the output, the
// anti-aliasing and the texture filtering. Choosing a preset sets those four values; a set of
// values that no preset has shows as "Custom". Nothing else is saved for a preset: the values are
// the truth, so a value changed by hand afterwards is never overwritten behind the player's back.
//
// And what to recommend for a game: a small table of games measured during this port's tests
// (kKnown), and for the others a rule over what the game's last session measured on this console
// (SessionMeasure, saved at the end of the session by graphics.cpp). The table, the rule and its
// numbers are in docs/VIDEO-PRESETS.md.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>

#include "settings_store.h"

namespace Eden::VideoPresets {

inline constexpr int kCount = 4;
inline constexpr const char* kKeys[kCount] = {"low", "balanced", "high", "ultra"};
// What the launcher shows (translated there).
inline constexpr const char* kLabels[kCount] = {"Low", "Balanced", "High", "Ultra"};

// A preset's values, as indices into settings_store.h's key tables.
struct Values {
    int resolution = kNativeResolution;  // kResolutionKeys
    int upscaling_filter = 0;            // kUpscalingFilterKeys
    int anti_aliasing = 0;               // kAntiAliasingKeys
    int anisotropy = 0;                  // kAnisotropyKeys
    friend constexpr bool operator==(const Values&, const Values&) = default;
};

template <std::size_t N>
constexpr int IndexOf(const char* const (&keys)[N], std::string_view key) {
    for (std::size_t i = 0; i < N; ++i)
        if (std::string_view(keys[i]) == key) return static_cast<int>(i);
    return -1;
}
constexpr Values Make(std::string_view resolution, std::string_view filter, std::string_view aa,
                      std::string_view anisotropy) {
    return {IndexOf(kResolutionKeys, resolution), IndexOf(kUpscalingFilterKeys, filter),
            IndexOf(kAntiAliasingKeys, aa), IndexOf(kAnisotropyKeys, anisotropy)};
}

// The table (docs/VIDEO-PRESETS.md says why each value). Low is the defaults of a new install:
// the game's own resolution, as a Switch would draw it.
inline constexpr Values kValues[kCount] = {
    Make("1x", "bilinear", "off", "auto"),   // Low
    Make("1.5x", "fsr", "fxaa", "4x"),       // Balanced
    Make("2x", "fsr", "smaa", "8x"),         // High
    Make("3x", "bicubic", "smaa", "16x"),    // Ultra
};
static_assert([] {
    for (const Values& v : kValues)
        if (v.resolution < 0 || v.upscaling_filter < 0 || v.anti_aliasing < 0 || v.anisotropy < 0) return false;
    return true;
}(), "every preset value names a key of settings_store.h");
static_assert(kValues[0] == Values{}, "Low is what a new install has");

// The preset a set of values is, or -1 (Custom).
constexpr int Match(const Values& values) {
    for (int i = 0; i < kCount; ++i)
        if (kValues[i] == values) return i;
    return -1;
}
inline Values Of(const Preferences& value) {
    return {value.resolution, value.upscaling_filter, value.anti_aliasing, value.anisotropy};
}

// ---- What a session measured ----
// The GPU's busy share of the wall clock while the game ran (0..1), its frames a second, the
// resolution it ran at, and the lowest the memory pool's largest free block went: the number
// that ends a session when it runs out (performance.h, graphics_memory_free; 0: not known).
struct Measurement {
    double gpu_share = -1;  // < 0: none
    double gpu_ms = -1;     // the GPU's busy milliseconds per frame the game made
    double fps = 0;
    int resolution = -1;    // kResolutionKeys index it was measured at
    unsigned long long min_free = 0;
    int seconds = 0;        // how long the GPU was measured
    bool Usable() const {
        return gpu_share >= 0 && gpu_share <= 1.5 && resolution >= 0 &&
               resolution < int(std::size(kResolutionKeys)) && seconds >= kMinimumSeconds && fps > 0;
    }
    static constexpr int kMinimumSeconds = 20;
};

// Where a recommendation comes from.
enum class Source { none, tested, measured };
struct Recommendation {
    int preset = -1;  // index into kKeys; -1: nothing to recommend
    Source source = Source::none;
};

// Games measured in this port's own test sessions (scratchpad runs: the "cpu second" lines'
// "GPU busy X ms a frame (..., N% of the time)" and the device heap, all at 1x). Only what those
// numbers support; see docs/VIDEO-PRESETS.md for each entry's figures.
struct Known {
    uint64_t title;
    int preset;
};
inline constexpr Known kKnown[] = {
    {0x0400486024DEC000ull, 0},  // An adventure game: the GPU 80-95% busy at 1x (14-18 ms a frame)
    {0x0400C3F00006E000ull, 0},  // A racing game: 7.3-7.9 GB of a 7.4-8.1 GB device heap in use at 1x
    {0x040074A01BF12000ull, 1},  // A digging game: 21-28% busy (5 ms) at 1x, 3 GB of the heap free
    {0x0400A3A01EE4C000ull, 1},  // A creature game: 7% busy (1.2 ms) at 1x, 3 GB of the heap free
};

// The rule for a game measured on this console. The GPU's share is taken to grow with the scale
// factor k (between the pixel count's k^2 and the fixed per-frame work's 1, as games are not all
// pixels), so the share at 1x is the measured one over the measured k, and a preset at scale k
// would take share_1x * k. A preset fits when that stays under kGpuBudget (70%: room for busier
// scenes than the measured ones) and the memory left after its larger render targets
// (kTargetsAt1x * (k^2 - k_measured^2)) stays over kMemoryHeadroom. So 2x (High) needs the game
// under 35% busy at 1x. The highest preset that fits; Low always does.
inline constexpr double kGpuBudget = 0.70;
inline constexpr double kTargetsAt1x = 256.0 * 1024 * 1024;   // a docked game's render targets at 1x, about
inline constexpr double kMemoryHeadroom = 1024.0 * 1024 * 1024;  // performance.h's kShortMemory
inline int RecommendFromMeasurement(const Measurement& m) {
    if (!m.Usable()) return -1;
    const double measured_scale = ResolutionScale(m.resolution);
    const double share_1x = m.gpu_share / measured_scale;
    for (int preset = kCount - 1; preset > 0; --preset) {
        const double k = ResolutionScale(kValues[preset].resolution);
        if (share_1x * k > kGpuBudget) continue;
        if (m.min_free != 0) {
            const double more = kTargetsAt1x * (k * k - measured_scale * measured_scale);
            if (double(m.min_free) - std::max(more, 0.0) < kMemoryHeadroom) continue;
        }
        return preset;
    }
    return 0;
}

inline Recommendation Recommend(uint64_t title, const Measurement& last) {
    for (const Known& known : kKnown)
        if (known.title == title) return {known.preset, Source::tested};
    const int preset = RecommendFromMeasurement(last);
    return preset >= 0 ? Recommendation{preset, Source::measured} : Recommendation{};
}

// ---- The measurements file ----
// config/video-measurements.json: { "<title>": { "gpu_share": 0.31, "gpu_ms": 5.2, "fps": 59.9,
// "resolution": "1x", "min_free_mb": 2900, "seconds": 30, "when": 1766000000 } }. The console's,
// not a profile's (it is about the machine). Capped at kMaxGames: the oldest go first.
inline constexpr std::size_t kMaxGames = 200;
inline std::string MeasurementsFile() { return ConfigFile("video-measurements.json"); }

inline Measurement LoadMeasurement(uint64_t title, const std::string& file = MeasurementsFile()) {
    Measurement m;
    if (!title) return m;
    std::string text;
    if (!Settings::ReadFile(file, text)) return m;
    const Settings::Json document = Settings::Json::parse(text, nullptr, false);
    const std::string key = Settings::TitleKey(title);
    if (!document.is_object() || !document.contains(key) || !document[key].is_object()) return m;
    const Settings::Json& entry = document[key];
    const auto number = [&](const char* name, double fallback) {
        return entry.contains(name) && entry[name].is_number() ? entry[name].get<double>() : fallback;
    };
    m.gpu_share = number("gpu_share", -1);
    m.gpu_ms = number("gpu_ms", -1);
    m.fps = number("fps", 0);
    m.seconds = static_cast<int>(number("seconds", 0));
    const double free_mb = number("min_free_mb", 0);
    m.min_free = free_mb > 0 ? static_cast<unsigned long long>(free_mb) << 20 : 0;
    m.resolution = entry.contains("resolution") && entry["resolution"].is_string() ?
        KeyIndex(entry["resolution"].get<std::string>(), kResolutionKeys, int(std::size(kResolutionKeys)), -1) : -1;
    return m;
}

inline bool SaveMeasurement(uint64_t title, const Measurement& m, long long when,
                            const std::string& file = MeasurementsFile()) {
    if (!title || !m.Usable()) return false;
    std::string text;
    Settings::Json document = Settings::ReadFile(file, text) ? Settings::Json::parse(text, nullptr, false) :
                                                               Settings::Json::object();
    if (!document.is_object()) document = Settings::Json::object();
    document[Settings::TitleKey(title)] = {
        {"gpu_share", std::round(m.gpu_share * 1000.0) / 1000.0},
        {"gpu_ms", std::round(m.gpu_ms * 100.0) / 100.0},
        {"fps", std::round(m.fps * 10.0) / 10.0},
        {"resolution", kResolutionKeys[m.resolution]},
        {"min_free_mb", static_cast<long long>(m.min_free >> 20)},
        {"seconds", m.seconds},
        {"when", when}};
    // An entry without a time counts as the oldest.
    const auto age = [](const Settings::Json& entry) {
        return entry.is_object() && entry.contains("when") && entry["when"].is_number_integer() ?
            entry["when"].get<long long>() : 0LL;
    };
    while (document.size() > kMaxGames) {
        auto oldest = document.begin();
        for (auto it = document.begin(); it != document.end(); ++it)
            if (age(*it) < age(*oldest)) oldest = it;
        document.erase(oldest);
    }
    return Settings::WriteFile(file, document.dump(2) + "\n");
}

// ---- Measuring a session ----
// Fed once a second (graphics.cpp) with the GPU's busy nanoseconds so far (hud_gpu_time.h), the
// frames the game has made so far and the free memory. The GPU is timed in one window of
// kWindowSeconds starting kSettleSeconds after the first picture (past the title screen's first
// loads and shader builds); the free memory is watched for the whole session.
struct SessionMeter {
    static constexpr double kSettleSeconds = 90.0;
    static constexpr double kWindowSeconds = 30.0;
    double first = -1;               // the first picture
    double window_start = -1;
    unsigned long long busy_start = 0, frames_start = 0;
    unsigned long long min_free = 0;
    Measurement result;
    // Whether the GPU should be timed now (the scheduler's timestamps: hud_gpu_time.h).
    bool WantsGpuTime(double now) const {
        return first >= 0 && result.gpu_share < 0 && now - first >= kSettleSeconds - 2.0;
    }
    // busy_valid: the timestamps are running and have results.
    void Tick(double now, unsigned long long busy_ns, bool busy_valid, unsigned long long frames,
              unsigned long long free_bytes, int resolution) {
        if (first < 0) first = now;
        if (free_bytes != 0 && (min_free == 0 || free_bytes < min_free)) min_free = free_bytes;
        if (result.gpu_share >= 0 || now - first < kSettleSeconds) return;
        if (!busy_valid) {
            window_start = -1;
            return;
        }
        if (window_start < 0) {
            window_start = now;
            busy_start = busy_ns;
            frames_start = frames;
            return;
        }
        const double wall = now - window_start;
        if (wall < kWindowSeconds) return;
        const double busy = static_cast<double>(busy_ns - busy_start) / 1e9;
        const unsigned long long made = frames - frames_start;
        result.gpu_share = std::clamp(busy / wall, 0.0, 1.0);
        result.fps = static_cast<double>(made) / wall;
        result.gpu_ms = made ? busy * 1000.0 / static_cast<double>(made) : -1;
        result.resolution = resolution;
        result.seconds = static_cast<int>(wall);
    }
    // The session's measurement, with the lowest free memory seen.
    Measurement Finish() const {
        Measurement m = result;
        m.min_free = min_free;
        return m;
    }
};

} // namespace Eden::VideoPresets

namespace Eden {
// At the end of a session (main.cpp, as the close begins): the session's measurement saved for
// the game (graphics.cpp; nothing in a build without it).
void SaveSessionMeasurement();
} // namespace Eden
