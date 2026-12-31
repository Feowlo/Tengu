// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "../home_art_helper.h"
#include "../storage_paths.h"
#include "pe/audio/console_sounds.hpp"
#include "pe/audio/sounds.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <string>
#include <vector>

namespace Eden {

// The PS5's own sounds for moving through the menus (pe/audio/console_sounds.hpp), read once for the process from the
// console's file by the page helper, on a thread; until they are here, or without them, the set in use plays its own.
struct ConsoleSounds {
    std::vector<float> move, end; // to another item; no further
    pe::audio::Clip move_clip, end_clip;
    std::atomic<bool> ready{false}, stop{false};
    std::future<void> reading;

    static ConsoleSounds& Mine() {
        static ConsoleSounds mine;
        return mine;
    }
    // While the launcher is open.
    struct Reading {
        explicit Reading(bool audible) {
            if (audible) Mine().Start();
        }
        ~Reading() { Mine().Stop(); }
    };
    void Start() {
        stop = false;
        if (ready || reading.valid()) return;
        reading = std::async(std::launch::async, [this] {
            const auto began = std::chrono::steady_clock::now();
            std::string data;
            const auto answer = Eden::HomeArt::ReadSounds(Eden::AppFile("page-helper.elf"), PAGE_LOADER_PORT, data, [this] { return stop.load(); });
            if (answer.status == Eden::HomeArt::Answer::Status::done) {
                move = pe::audio::console_sound(data, "psfx_focus_move");
                end = pe::audio::console_sound(data, "psfx_cannot_move");
                move_clip = {move.data(), move.size() / 2};
                end_clip = {end.data(), end.size() / 2};
                if (!move.empty()) ready = true;
            }
            std::fprintf(stderr, "[Tengu] console sounds: %zu bytes read, move %zu frames, end %zu frames, %lld ms%s%s\n", data.size(),
                         move.size() / 2, end.size() / 2,
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count()),
                         answer.why.empty() ? "" : ": ", answer.why.c_str());
        });
    }
    // The launcher is closing: at most a tenth of a second. Asked again by the next one when it did not get there.
    void Stop() {
        stop = true;
        if (reading.valid()) reading.get();
    }
    // The cue, by the console's sound or else by the set in use.
    void Play(pe::audio::Mixer& mixer, pe::audio::Cue cue, pe::audio::SoundBank& set) const {
        const pe::audio::Clip* clip = !ready ? nullptr : cue == pe::audio::Cue::focus || cue == pe::audio::Cue::page ? &move_clip :
                                      cue == pe::audio::Cue::boundary && end_clip.frames != 0 ? &end_clip : nullptr;
        if (clip == nullptr) return set.play(mixer, cue);
        pe::audio::PlayParams params;
        params.bus = pe::audio::Bus::ui;
        mixer.play_clip(clip, params);
    }
};

} // namespace Eden
