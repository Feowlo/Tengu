// How many frames a second each game made when it was played last: frame generation leaves alone what runs at 60 by itself
// (PlanFrameGen). Of the game's own frames, never the generated ones. Checked on the PC (preferences_check.cpp).
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cmath>
#include <cstdint>
#include <string>
#include "settings_store.h"

namespace Eden {
// What frame generation does for a game: nothing for one that makes that rate by itself. `measured`: the frames a second it made when it
// was played last (0: not known), `output`: the output's rate, which is the most there can be.
inline constexpr double kRunsAt60 = 55.0;
struct FrameGenPlan {
    bool on;
    int hz;
};
constexpr FrameGenPlan PlanFrameGen(bool wanted, int chosen, double measured, int output) {
    const int hz = chosen < output ? chosen : output;
    return {wanted && !(measured >= kRunsAt60 && hz <= 60), hz};
}
} // namespace Eden

namespace Eden::GameRates {
// config/game-rates.json: { "<title>": 59.9 }
inline std::string File() { return ConfigFile("game-rates.json"); }
inline Settings::Json Read(const std::string& file) {
    std::string text;
    Settings::Json all = Settings::ReadFile(file, text) ? Settings::Json::parse(text, nullptr, false) : Settings::Json::object();
    return all.is_object() ? all : Settings::Json::object();
}
// 0: not known.
inline double Load(uint64_t title, const std::string& file = File()) {
    const Settings::Json all = Read(file);
    const auto at = all.find(Settings::TitleKey(title));
    return title && at != all.end() && at->is_number() ? at->get<double>() : 0;
}
inline bool Save(uint64_t title, double rate, const std::string& file = File()) {
    if (!title || rate <= 0) return false;
    Settings::Json all = Read(file);
    const std::string key = Settings::TitleKey(title);
    if (all.size() >= 1000 && !all.contains(key)) all.erase(all.begin()); // (never without an end)
    all[key] = std::round(rate * 10.0) / 10.0;
    return Settings::WriteFile(file, all.dump(2) + "\n");
}
// While the game runs (it may be closed from the PS5's menu): written only when it says something else of 60 than the file does.
inline bool Note(uint64_t title, double rate, const std::string& file = File()) {
    if (!title || rate <= 0) return false;
    const double before = Load(title, file);
    return (before <= 0 || (before >= kRunsAt60) != (rate >= kRunsAt60)) && Save(title, rate, file);
}

// Fed about once a second with the frames the game made so far.
class Meter {
public:
    void Tick(double now, unsigned long long frames) {
        if (first_ < 0) first_ = now;
        const double time = now - last_;
        // The first minute is loading and logos; under 5 a second it loads, or stands still behind the PS5's menu.
        if (last_ >= 0 && frames >= frames_ && time > 0.2 && now - first_ > kSettle && double(frames - frames_) / time >= 5.0)
            time_ += time, made_ += frames - frames_;
        last_ = now, frames_ = frames;
    }
    // 0: played too short.
    double Rate() const { return time_ >= kLeast ? double(made_) / time_ : 0; }

private:
    static constexpr double kSettle = 60.0, kLeast = 60.0;
    double first_ = -1, last_ = -1, time_ = 0;
    unsigned long long frames_ = 0, made_ = 0;
};
} // namespace Eden::GameRates

namespace Eden {
// Of the running game, now and then (graphics.cpp); not on a thread that draws.
void NoteGameRate();
} // namespace Eden
