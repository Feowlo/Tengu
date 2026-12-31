// SPDX-License-Identifier: GPL-3.0-or-later
// 5.1 sound for games: when they are told that surround speakers are there, and the channel order
// between Eden's streams and the PS5's 8-channel AudioOut port. No Eden or PS5 types, so the host
// check runs it alone.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Eden::Surround {
// Settings > Audio > Sound output (settings_store.h kSoundOutputKeys, same order).
enum class Mode : int { Automatic = 0, Stereo = 1, Surround = 2 };

inline constexpr std::size_t kGameChannels = 6;
inline constexpr std::size_t kPortChannels = 8;

// What an 8-channel main port said when tried (sceAudioOutGetPortState).
struct Console {
    bool opened = false;  // the port opened
    bool known = false;   // its state could be read
    int channels = 0;     // the channels the console sends to what is connected (2, 6 or 8)
};

// Whether games are told of, and may play, 5.1. Automatic asks for the console's own output to be
// at least 5.1: a stereo listener then keeps the stereo mix the game itself makes, rather than six
// channels folded down by the system with weights that are not documented.
inline constexpr bool Enabled(Mode mode, const Console& console) {
    if (mode == Mode::Stereo || !console.opened) return false;
    return mode == Mode::Surround || (console.known && console.channels >= static_cast<int>(kGameChannels));
}

// A Switch stream is FL FR FC LFE RL RR (AudioCore::Channels). The port's plain S16 8-channel
// format (2) starts FL FR FC LFE and has the surround pair of a 5.1 set next, then a second pair
// for 7.1; its "standard" format (6) has these two pairs the other way round. So with the plain
// format the six keep their places and the last two are silent.
// `in` is read two samples past its last frame (a whole vector per frame).
inline void ToPort(const std::int16_t* in, std::int16_t* out, std::size_t frames) {
    for (std::size_t frame = 0; frame < frames; ++frame) {
        std::memcpy(out + frame * kPortChannels, in + frame * kGameChannels, kPortChannels * sizeof(*in));
        out[frame * kPortChannels + 6] = 0;
        out[frame * kPortChannels + 7] = 0;
    }
}

// Six channels on a stereo port, for a stream whose 8-channel port was refused: the weights of
// Eden's own downmix (sink_stream.cpp AppendBuffer).
inline void ToStereo(const std::int16_t* in, std::int16_t* out, std::size_t frames) {
    for (std::size_t frame = 0; frame < frames; ++frame) {
        const std::int16_t* s = in + frame * kGameChannels;
        const float shared = 0.596f * s[2] + 0.354f * s[3];
        const float left = 1.0f * s[0] + shared + 0.707f * s[4];
        const float right = 1.0f * s[1] + shared + 0.707f * s[5];
        out[frame * 2] = static_cast<std::int16_t>(std::min(std::max(left, -32768.0f), 32767.0f));
        out[frame * 2 + 1] = static_cast<std::int16_t>(std::min(std::max(right, -32768.0f), 32767.0f));
    }
}
} // namespace Eden::Surround
